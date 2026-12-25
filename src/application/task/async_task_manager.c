#include "application/task/async_task_manager.h"
#include "application/notification/usecases.h"
#include "infrastructure/repositories/async_task_repo_impl.h"
#include "common/worker_pool.h"
#include "common/db.h"
#include "common/response.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    csilk_db_pool_t*           pool;
    int64_t                    task_id;
    int64_t                    user_id;
    char                       task_type[64];
    mf_async_task_fn_t         fn;
    void*                      arg;
    mf_async_task_cleanup_fn_t cleanup;
} async_task_work_item_t;

static scheduler_worker_pool_t* s_async_pool = NULL;
static bool                     s_mgr_shutdown = false;
static pthread_mutex_t          s_mgr_mutex = PTHREAD_MUTEX_INITIALIZER;

static void
execute_task_worker(void* raw)
{
    async_task_work_item_t* item = (async_task_work_item_t*)raw;
    if (!item) {
        return;
    }

    mf_async_task_repo_mark_running(item->pool, item->task_id, "In progress");

    char* result_json = NULL;
    char  err_buf[512] = {0};
    int   rc = -1;
    if (item->fn) {
        rc = item->fn(item->pool,
                      item->task_id,
                      item->user_id,
                      item->arg,
                      &result_json,
                      err_buf,
                      sizeof(err_buf));
    }

    if (rc == 0) {
        mf_async_task_repo_mark_completed(
            item->pool, item->task_id, result_json ? result_json : "{}", "Completed");
    } else {
        mf_async_task_repo_mark_failed(
            item->pool, item->task_id, err_buf[0] ? err_buf : "Background task execution failed");
    }

    if (item->user_id > 0 && item->task_type[0] &&
        strcmp(item->task_type, "im_chat") != 0 &&
        strcmp(item->task_type, "skill_test") != 0) {
        const char* label = "Background task";
        const char* action_url = "/settings";
        if (strcmp(item->task_type, "system_backup_create") == 0) {
            label = "Database hot backup";
            action_url = "/settings";
        } else if (strncmp(item->task_type, "import_", 7) == 0 ||
                   strcmp(item->task_type, "file_parse") == 0) {
            label = "Data import";
            action_url = "/tasks";
        } else if (strcmp(item->task_type, "mcp_server_refresh") == 0) {
            label = "MCP tool sync";
            action_url = "/mcp";
        }

        char title[128];
        snprintf(title, sizeof(title), "%s%s", label, rc == 0 ? "Completed" : "Failed");
        const char* content =
            (rc == 0) ? "Background async task has completed." : (err_buf[0] ? err_buf : "Background task execution failed");
        /* task_id is the async_tasks auto-increment primary key, ensuring a terminal task emits at most one notification without suppressing later resubmissions */
        char dedup_key[64];
        snprintf(dedup_key, sizeof(dedup_key), "task:%lld", (long long)item->task_id);
        notification_emit_cmd_t ncmd = {
            .user_id = item->user_id,
            .category = "task",
            .severity = (rc == 0) ? "success" : "error",
            .title = title,
            .content = content,
            .action_url = action_url,
            .dedup_key = dedup_key,
        };
        notification_usecase_emit(item->pool, &ncmd, NULL);
    }

    free(result_json);
    if (item->cleanup) {
        item->cleanup(item->arg);
    }
    free(item);
}

int
mf_async_task_manager_init(csilk_db_pool_t* pool, int num_threads)
{
    pthread_mutex_lock(&s_mgr_mutex);
    s_mgr_shutdown = false;
    if (!s_async_pool) {
        int threads = num_threads > 0 ? num_threads : 4;
        s_async_pool = scheduler_worker_pool_create(threads);
    }
    bool pool_ok = (s_async_pool != NULL);
    pthread_mutex_unlock(&s_mgr_mutex);

    if (!pool_ok) {
        return -1;
    }
    if (pool) {
        mf_async_task_repo_fail_stale(pool);
    }
    return 0;
}

void
mf_async_task_manager_shutdown(void)
{
    pthread_mutex_lock(&s_mgr_mutex);
    s_mgr_shutdown = true;
    scheduler_worker_pool_t* p = s_async_pool;
    s_async_pool = NULL;
    pthread_mutex_unlock(&s_mgr_mutex);

    if (p) {
        scheduler_worker_pool_destroy(p);
    }
}

int64_t
mf_async_task_submit(csilk_db_pool_t*                      pool,
                     int64_t                    user_id,
                     const char*                task_type,
                     const char*                dedupe_key,
                     const char*                initial_message,
                     mf_async_task_fn_t         fn,
                     void*                      arg,
                     mf_async_task_cleanup_fn_t cleanup,
                     bool*                      out_deduplicated)
{
    if (out_deduplicated) {
        *out_deduplicated = false;
    }
    if (!pool || user_id <= 0 || !task_type || !task_type[0] || !fn) {
        if (cleanup) {
            cleanup(arg);
        }
        return -1;
    }

    csilk_db_pool_t* db_pool = pool;

    pthread_mutex_lock(&s_mgr_mutex);
    if (s_mgr_shutdown) {
        pthread_mutex_unlock(&s_mgr_mutex);
        if (cleanup) {
            cleanup(arg);
        }
        return -1;
    }
    if (!s_async_pool) {
        s_async_pool = scheduler_worker_pool_create(4);
    }
    scheduler_worker_pool_t* worker_pool = s_async_pool;

    if (!worker_pool) {
        pthread_mutex_unlock(&s_mgr_mutex);
        if (cleanup) {
            cleanup(arg);
        }
        return -1;
    }
    pthread_mutex_unlock(&s_mgr_mutex);

    if (dedupe_key && dedupe_key[0]) {
        int64_t existing_id = 0;
        if (mf_async_task_repo_find_active_dedupe(db_pool, user_id, dedupe_key, &existing_id) > 0 &&
            existing_id > 0) {
            if (cleanup) {
                cleanup(arg);
            }
            if (out_deduplicated) {
                *out_deduplicated = true;
            }
            return existing_id;
        }
    }

    int64_t task_id = mf_async_task_repo_insert(
        db_pool, user_id, task_type, dedupe_key, initial_message);
    if (task_id <= 0) {
        if (cleanup) {
            cleanup(arg);
        }
        return -1;
    }

    async_task_work_item_t* item = calloc(1, sizeof(*item));
    if (!item) {
        mf_async_task_repo_mark_failed(db_pool, task_id, "Out of memory");
        if (cleanup) {
            cleanup(arg);
        }
        return -1;
    }
    item->pool = db_pool;
    item->task_id = task_id;
    item->user_id = user_id;
    snprintf(item->task_type, sizeof(item->task_type), "%s", task_type);
    item->fn = fn;
    item->arg = arg;
    item->cleanup = cleanup;

    pthread_mutex_lock(&s_mgr_mutex);
    if (s_mgr_shutdown || s_async_pool != worker_pool) {
        pthread_mutex_unlock(&s_mgr_mutex);
        free(item);
        mf_async_task_repo_mark_failed(db_pool, task_id, "Background task queue is shut down");
        if (cleanup) {
            cleanup(arg);
        }
        return -1;
    }
    int sub_rc = scheduler_worker_pool_submit(worker_pool, execute_task_worker, item);
    pthread_mutex_unlock(&s_mgr_mutex);
    if (sub_rc != 0) {
        CSILK_LOG_W("async_task_submit failed to enqueue task_id=%lld type=%s rc=%d",
                    (long long)task_id,
                    task_type,
                    sub_rc);
        free(item);
        mf_async_task_repo_mark_failed(
            db_pool,
            task_id,
            sub_rc == SCHEDULER_WORKER_POOL_ERR_FULL ? "Background task queue is full; please retry later"
                                                     : "Background task queue is shut down");
        if (cleanup) {
            cleanup(arg);
        }
        return -1;
    }

    return task_id;
}

int
mf_async_task_update_progress(csilk_db_pool_t* pool, int64_t task_id, int progress, const char* message)
{
    return mf_async_task_repo_update_progress(pool, task_id, progress, message);
}

csilk_json_t*
mf_async_task_get(csilk_db_pool_t* pool, int64_t user_id, int64_t task_id)
{
    return mf_async_task_repo_get(pool, user_id, task_id);
}

csilk_json_t*
mf_async_task_list_paged(csilk_db_pool_t*       pool,
                         int64_t     user_id,
                         const char* status,
                         const char* task_type,
                         int64_t     page,
                         int64_t     page_size,
                         int64_t*    out_total)
{
    return mf_async_task_repo_list_paged(
        pool, user_id, status, task_type, page, page_size, out_total);
}

csilk_json_t*
mf_async_task_list(
    csilk_db_pool_t* pool, int64_t user_id, const char* status, const char* task_type, int limit)
{
    return mf_async_task_repo_list(pool, user_id, status, task_type, limit);
}

void
mf_async_task_respond_submitted(
    csilk_ctx_t* c, int64_t task_id, const char* task_type, bool deduplicated, csilk_json_t* extra)
{
    csilk_json_t* data = extra ? extra : csilk_json_object();
    csilk_json_add_number(data, "task_id", (double)task_id);
    csilk_json_add_string(data, "task_type", task_type ? task_type : "");
    csilk_json_add_string(data, "status", "pending");
    csilk_json_add_bool(data, "deduplicated", deduplicated);
    respond_ok(c, data);
}

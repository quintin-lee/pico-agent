#include "interfaces/http/controllers/runner_controller.h"

#include "common/ctx.h"
#include "common/db.h"
#include "common/response.h"
#include "common/worker_pool.h"
#include "csilk/core/ctx/async.h"
#include "csilk/core/plugin_spi.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/runner/runner_broker.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    csilk_async_op_t* op;
    _Atomic int       ref_count;
    int64_t           user_id;
    char              runner_id[64];
    int               wait_ms;
    int               rc;
    _Atomic(char*)    job_json;
} runner_poll_task_t;

static pthread_mutex_t          s_poll_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static scheduler_worker_pool_t* s_poll_pool = NULL;
static atomic_bool              s_poll_stopping = false;

static void
runner_poll_task_unref(runner_poll_task_t* task)
{
    if (!task) {
        return;
    }
    if (atomic_fetch_sub_explicit(&task->ref_count, 1, memory_order_acq_rel) == 1) {
        char* leftover = atomic_exchange_explicit(&task->job_json, NULL, memory_order_acq_rel);
        free(leftover);
        free(task);
    }
}

static void
runner_poll_task_unref_cb(void* arg)
{
    runner_poll_task_unref((runner_poll_task_t*)arg);
}

static void
runner_poll_respond_sync(csilk_ctx_t* c, int rc, char* job_json)
{
    if (rc != 0) {
        free(job_json);
        respond_not_found(c);
        return;
    }
    csilk_json_t* res = csilk_json_object();
    if (job_json) {
        csilk_json_t* parsed = csilk_json_parse(job_json);
        free(job_json);
        if (parsed) {
            csilk_json_add_object(res, "job", parsed);
        } else {
            csilk_json_add_null(res, "job");
        }
    } else {
        csilk_json_add_null(res, "job");
    }
    respond_ok(c, res);
}

static void
runner_poll_on_complete(csilk_ctx_t* c, void* result)
{
    runner_poll_task_t* task = (runner_poll_task_t*)result;
    if (!c) {
        return;
    }
    if (!task) {
        respond_error(c, 500, "Runner poll failed");
        csilk_ctx_send_response(c);
        return;
    }
    char* job_json = atomic_exchange_explicit(&task->job_json, NULL, memory_order_acq_rel);
    runner_poll_respond_sync(c, task->rc, job_json);
    csilk_ctx_send_response(c);
}

static void
runner_poll_worker(void* arg)
{
    runner_poll_task_t* task = (runner_poll_task_t*)arg;
    if (!task) {
        return;
    }
    if (atomic_load_explicit(&s_poll_stopping, memory_order_acquire) ||
        !csilk_async_op_is_alive(task->op)) {
        csilk_async_op_cancel(task->op);
        runner_poll_task_unref(task);
        return;
    }

    char* job_json = NULL;
    int   rc = runner_broker_poll_job(task->user_id, task->runner_id, task->wait_ms, &job_json);
    task->rc = rc;
    atomic_store_explicit(&task->job_json, job_json, memory_order_release);

    if (!csilk_async_op_is_alive(task->op)) {
        csilk_async_op_cancel(task->op);
        char* leftover = atomic_exchange_explicit(&task->job_json, NULL, memory_order_acq_rel);
        free(leftover);
        runner_poll_task_unref(task);
        return;
    }
    if (csilk_async_op_complete(task->op, task) < 0) {
        char* leftover = atomic_exchange_explicit(&task->job_json, NULL, memory_order_acq_rel);
        free(leftover);
    }
    runner_poll_task_unref(task);
}

int
runner_controller_init(int pool_threads)
{
    int threads = pool_threads > 0 ? pool_threads : 8;
    if (threads < 2) {
        threads = 2;
    } else if (threads > 32) {
        threads = 32;
    }
    pthread_mutex_lock(&s_poll_pool_lock);
    if (s_poll_pool) {
        atomic_store_explicit(&s_poll_stopping, false, memory_order_release);
        pthread_mutex_unlock(&s_poll_pool_lock);
        return 0;
    }
    atomic_store_explicit(&s_poll_stopping, false, memory_order_release);
    scheduler_worker_pool_t* created = scheduler_worker_pool_create(threads);
    if (!created) {
        pthread_mutex_unlock(&s_poll_pool_lock);
        return -1;
    }
    s_poll_pool = created;
    pthread_mutex_unlock(&s_poll_pool_lock);
    return 0;
}

void
runner_controller_shutdown(void)
{
    pthread_mutex_lock(&s_poll_pool_lock);
    atomic_store_explicit(&s_poll_stopping, true, memory_order_release);
    scheduler_worker_pool_t* pool = s_poll_pool;
    s_poll_pool = NULL;
    pthread_mutex_unlock(&s_poll_pool_lock);
    if (pool) {
        scheduler_worker_pool_destroy(pool);
    }
}

static void
api_runners_register_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }
    const char* name = csilk_json_get_string(body, "name");
    const char* hostname = csilk_json_get_string(body, "hostname");
    const char* os = csilk_json_get_string(body, "os");
    const char* ws = csilk_json_get_string(body, "workspace_root");
    const char* ws_ctx = csilk_json_get_string(body, "workspace_context");
    const char* sb_s = csilk_json_get_string(body, "sandbox_mode");
    const char* ap_s = csilk_json_get_string(body, "approval_policy");

    ai_sandbox_mode_t    req_sb = ai_sandbox_mode_from_string(sb_s);
    ai_approval_policy_t req_ap = ai_approval_policy_from_string(ap_s);

    char runner_id[64] = {0};
    int  rc = runner_broker_register(user_id,
                                    name,
                                    hostname,
                                    os,
                                    ws,
                                    ws_ctx,
                                    req_sb,
                                    req_ap,
                                    runner_id,
                                    sizeof(runner_id));
    csilk_json_free(body);
    if (rc != 0) {
        respond_error(c, 500, "Failed to register local Runner");
        return;
    }
    ai_sandbox_mode_t eff_sb = req_sb;
    runner_info_t     info;
    if (runner_broker_get(user_id, runner_id, &info) == 0) {
        eff_sb = info.sandbox_mode;
    } else {
        ai_sandbox_mode_t max_sb = runner_broker_max_sandbox_mode();
        if (eff_sb > max_sb) {
            eff_sb = max_sb;
        }
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "runner_id", runner_id);
    csilk_json_add_string(res, "sandbox_mode", ai_sandbox_mode_to_string(eff_sb));
    csilk_json_add_string(res, "approval_policy", ai_approval_policy_to_string(req_ap));
    respond_ok(c, res);
}

static void
api_runners_list_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    csilk_json_t* arr = runner_broker_list_for_user(user_id);
    respond_ok(c, arr);
}

static void
api_runners_delete_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    const char* runner_id = csilk_ctx_get_param(c, "id");
    if (!runner_id || !runner_id[0]) {
        respond_bad_request(c, "Missing runner id");
        return;
    }
    if (runner_broker_unregister(user_id, runner_id) != 0) {
        respond_not_found(c);
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "deleted", true);
    respond_ok(c, res);
}

static void
api_runners_poll_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    const char* runner_id = csilk_ctx_get_param(c, "id");
    if (!runner_id || !runner_id[0]) {
        respond_bad_request(c, "Missing runner id");
        return;
    }
    int           wait_ms = 15000;
    csilk_json_t* body = mf_bind_json(c);
    if (body) {
        int64_t req_wait = db_get_int(body, "wait_ms");
        if (req_wait == 0 && csilk_json_get(body, "wait_ms") != NULL) {
            wait_ms = 0;
        } else if (req_wait > 0 && req_wait <= 20000) {
            wait_ms = (int)req_wait;
        }
        csilk_json_free(body);
    }

    pthread_mutex_lock(&s_poll_pool_lock);
    scheduler_worker_pool_t* pool = s_poll_pool;
    bool                     stopping = atomic_load_explicit(&s_poll_stopping, memory_order_acquire);
    pthread_mutex_unlock(&s_poll_pool_lock);

    if (wait_ms > 0 && pool && !stopping) {
        runner_poll_task_t* task = (runner_poll_task_t*)calloc(1, sizeof(*task));
        if (!task) {
            respond_error(c, 500, "Out of memory");
            return;
        }
        atomic_init(&task->ref_count, 2);
        atomic_init(&task->job_json, NULL);
        task->user_id = user_id;
        snprintf(task->runner_id, sizeof(task->runner_id), "%s", runner_id);
        task->wait_ms = wait_ms;
        task->rc = -1;

        task->op = csilk_async_op_begin(c, 0, runner_poll_on_complete, NULL, task);
        if (!task->op) {
            free(task);
            respond_error(c, 500, "Failed to start async runner poll");
            return;
        }
        csilk_ctx_defer(c, runner_poll_task_unref_cb, task);

        pthread_mutex_lock(&s_poll_pool_lock);
        int submit_rc = (s_poll_pool && !atomic_load_explicit(&s_poll_stopping, memory_order_acquire))
                            ? scheduler_worker_pool_submit(s_poll_pool, runner_poll_worker, task)
                            : SCHEDULER_WORKER_POOL_ERR_SHUTDOWN;
        pthread_mutex_unlock(&s_poll_pool_lock);
        if (submit_rc != 0) {
            csilk_async_op_cancel(task->op);
            csilk_ctx_set_async(c, 0);
            runner_poll_task_unref(task);
            respond_error(c, 503, "Runner poll queue busy");
            return;
        }
        return;
    }

    char* job_json = NULL;
    int   rc = runner_broker_poll_job(user_id, runner_id, wait_ms, &job_json);
    runner_poll_respond_sync(c, rc, job_json);
}

static void
api_runners_job_result_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    const char* runner_id = csilk_ctx_get_param(c, "id");
    const char* job_id = csilk_ctx_get_param(c, "job_id");
    if (!runner_id || !job_id) {
        respond_bad_request(c, "Missing runner id or job id");
        return;
    }
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }
    const char* result_json = csilk_json_get_string(body, "result_json");
    const char* output = csilk_json_get_string(body, "output");
    const char* diff_path = csilk_json_get_string(body, "diff_path");
    const char* diff_text = csilk_json_get_string(body, "diff_text");

    int rc = runner_broker_complete_job(
        user_id, runner_id, job_id, result_json, output, diff_path, diff_text);
    csilk_json_free(body);
    if (rc != 0) {
        respond_not_found(c);
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    respond_ok(c, res);
}

static void
api_ai_approval_respond_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    const char* request_id = csilk_ctx_get_param(c, "id");
    if (!request_id || !request_id[0]) {
        respond_bad_request(c, "Missing approval request id");
        return;
    }
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }
    const char* dec_s = csilk_json_get_string(body, "decision");
    const char* feedback = csilk_json_get_string(body, "feedback");
    int         rc = runner_approval_respond(
        user_id, request_id, ai_approval_decision_from_string(dec_s), feedback);
    csilk_json_free(body);
    if (rc != 0) {
        respond_not_found(c);
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    respond_ok(c, res);
}

void
register_runner_routes(csilk_app_t* app)
{
    csilk_app_post_ext(app,
                       "/api/runners/register",
                       api_runners_register_handler,
                       NULL,
                       NULL,
                       "Register local runner",
                       "Register a local coding executor for the authenticated user");
    csilk_app_get_ext(app,
                      "/api/runners",
                      api_runners_list_handler,
                      NULL,
                      NULL,
                      "List local runners",
                      "List paired local runners owned by the authenticated user");
    csilk_app_delete_ext(app,
                         "/api/runners/:id",
                         api_runners_delete_handler,
                         NULL,
                         NULL,
                         "Unregister local runner",
                         "Remove a paired local runner");
    csilk_app_post_ext(app,
                       "/api/runners/:id/poll",
                       api_runners_poll_handler,
                       NULL,
                       NULL,
                       "Poll runner job",
                       "Long-poll for pending coding tool jobs");
    csilk_app_post_ext(app,
                       "/api/runners/:id/jobs/:job_id/result",
                       api_runners_job_result_handler,
                       NULL,
                       NULL,
                       "Submit runner job result",
                       "Complete a dispatched coding tool job");
    csilk_app_post_ext(app,
                       "/api/ai/approvals/:id/respond",
                       api_ai_approval_respond_handler,
                       NULL,
                       NULL,
                       "Respond to approval request",
                       "Allow or deny a pending coding tool approval request");
}

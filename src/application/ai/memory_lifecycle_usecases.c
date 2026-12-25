#include "application/ai/memory_lifecycle_usecases_priv.h"
#include "application/ai/memory_usecases.h"
#include "common/db.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/memory_sync.h"
#include <stdlib.h>
#include <string.h>

#define BATCH_MAX_IDS 100

static int
transition_status(csilk_db_pool_t* pool,
                  int64_t          user_id,
                  int64_t          id,
                  const char*      required_from,
                  bool             clear_past_expiry,
                  csilk_json_t**   out_data,
                  int*             out_code,
                  char*            out_msg,
                  size_t           msg_sz)
{
    if (!pool || user_id <= 0 || id <= 0 || !out_data) {
        memory_lifecycle_usecases_priv_set_err(
            out_code, out_msg, msg_sz, 1002, "Invalid parameter");
        return -1;
    }
    ai_memory_sync_flush_completions(pool);
    ai_memory_distill_flush_pending(pool);

    csilk_json_t* cur = mf_ai_memory_repo_get(pool, user_id, id);
    if (!cur) {
        memory_lifecycle_usecases_priv_set_err(
            out_code, out_msg, msg_sz, 1003, "Memory entry not found or access denied");
        return -1;
    }

    const char* cur_status = csilk_json_get_string(cur, "status");
    const char* cur_exp = csilk_json_get_string(cur, "expires_at");
    if (required_from && cur_status && strcmp(cur_status, required_from) != 0) {
        if (strcmp(cur_status, "active") == 0) {
            *out_data = cur;
            memory_lifecycle_usecases_priv_set_err(out_code, out_msg, msg_sz, 0, "ok");
            return 0;
        }
        csilk_json_free(cur);
        memory_lifecycle_usecases_priv_set_err(
            out_code, out_msg, msg_sz, 1004, "Current state does not allow this operation");
        return -1;
    }

    bool clear_exp = false;
    if (clear_past_expiry && cur_exp && cur_exp[0]) {
        char today[32];
        memory_lifecycle_usecases_priv_local_today_s(today);
        if (strncmp(cur_exp, today, 10) < 0) {
            clear_exp = true;
        }
    }
    csilk_json_free(cur);

    csilk_db_pool_t* db = pool;
    db_tx_scope_t    scope;
    if (db_tx_scope_begin(db, "memory_transition", &scope) != 0) {
        memory_lifecycle_usecases_priv_set_err(
            out_code, out_msg, msg_sz, 500, "Failed to start transaction");
        return -1;
    }
    if (mf_ai_memory_repo_update_ex(
            pool, user_id, id, NULL, NULL, NULL, -1, 1, -1, "active", NULL, clear_exp) != 0) {
        db_tx_scope_rollback(db, &scope);
        memory_lifecycle_usecases_priv_set_err(
            out_code, out_msg, msg_sz, 500, "Failed to update memory state");
        return -1;
    }
    (void)mf_ai_memory_repo_update_link_stale(pool, user_id, id, false, NULL, 0, true, "");
    (void)mf_ai_memory_repo_clear_archive_meta(pool, user_id, id);
    csilk_json_t* updated = mf_ai_memory_repo_get(pool, user_id, id);
    if (updated) {
        mf_memory_usecase_enqueue_sync_in_tx(pool, user_id, updated);
    }
    if (db_tx_scope_commit(db, &scope) != 0) {
        db_tx_scope_rollback(db, &scope);
        if (updated) {
            csilk_json_free(updated);
        }
        memory_lifecycle_usecases_priv_set_err(
            out_code, out_msg, msg_sz, 500, "Failed to commit state change");
        return -1;
    }
    ai_memory_sync_kick(pool);
    *out_data = updated ? updated : csilk_json_object();
    memory_lifecycle_usecases_priv_set_err(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

int
mf_memory_usecase_approve(csilk_db_pool_t* pool,
                          int64_t          user_id,
                          int64_t          id,
                          csilk_json_t**   out_data,
                          int*             out_code,
                          char*            out_msg,
                          size_t           msg_sz)
{
    return transition_status(
        pool, user_id, id, "candidate", false, out_data, out_code, out_msg, msg_sz);
}

int
mf_memory_usecase_restore(csilk_db_pool_t* pool,
                          int64_t          user_id,
                          int64_t          id,
                          csilk_json_t**   out_data,
                          int*             out_code,
                          char*            out_msg,
                          size_t           msg_sz)
{
    return transition_status(
        pool, user_id, id, "archived", true, out_data, out_code, out_msg, msg_sz);
}

static int
apply_single_batch_op(csilk_db_pool_t* pool, int64_t user_id, int64_t id, const char* action)
{
    csilk_json_t* res = NULL;
    int           code = 0;
    char          msg[128] = {0};
    int           rc = -1;

    if (strcmp(action, "approve") == 0) {
        rc = mf_memory_usecase_approve(pool, user_id, id, &res, &code, msg, sizeof(msg));
    } else if (strcmp(action, "restore") == 0) {
        rc = mf_memory_usecase_restore(pool, user_id, id, &res, &code, msg, sizeof(msg));
    } else if (strcmp(action, "delete") == 0) {
        rc = mf_memory_usecase_delete(pool, user_id, id, &code, msg, sizeof(msg));
    } else {
        mf_memory_update_cmd_t cmd = {0};
        cmd.user_id = user_id;
        cmd.id = id;
        cmd.pinned = -1;
        cmd.enabled = -1;
        cmd.locked = -1;
        if (strcmp(action, "archive") == 0) {
            cmd.status = "archived";
        } else if (strcmp(action, "enable") == 0) {
            cmd.enabled = 1;
        } else if (strcmp(action, "disable") == 0) {
            cmd.enabled = 0;
        } else if (strcmp(action, "lock") == 0) {
            cmd.locked = 1;
        } else if (strcmp(action, "unlock") == 0) {
            cmd.locked = 0;
        } else {
            return -1;
        }
        rc = mf_memory_usecase_update(pool, &cmd, &res, &code, msg, sizeof(msg));
    }
    if (res) {
        csilk_json_free(res);
    }
    return rc;
}

int
mf_memory_usecase_batch(csilk_db_pool_t*    pool,
                        int64_t             user_id,
                        const csilk_json_t* ids_arr,
                        const char*         action,
                        csilk_json_t**      out_data,
                        int*                out_code,
                        char*               out_msg,
                        size_t              msg_sz)
{
    if (!pool || user_id <= 0 || !ids_arr || !csilk_json_is_array(ids_arr) || !action ||
        !action[0] || !out_data) {
        memory_lifecycle_usecases_priv_set_err(
            out_code, out_msg, msg_sz, 1002, "Invalid parameter");
        return -1;
    }
    if (strcmp(action, "approve") != 0 && strcmp(action, "restore") != 0 &&
        strcmp(action, "archive") != 0 && strcmp(action, "delete") != 0 &&
        strcmp(action, "enable") != 0 && strcmp(action, "disable") != 0 &&
        strcmp(action, "lock") != 0 && strcmp(action, "unlock") != 0) {
        memory_lifecycle_usecases_priv_set_err(
            out_code, out_msg, msg_sz, 1002, "Unsupported batch operation");
        return -1;
    }
    size_t n = csilk_json_array_size(ids_arr);
    if (n == 0 || n > BATCH_MAX_IDS) {
        memory_lifecycle_usecases_priv_set_err(
            out_code, out_msg, msg_sz, 1002, "ids count must be between 1 and 100");
        return -1;
    }

    int           succeeded = 0;
    int           failed = 0;
    csilk_json_t* failed_ids = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* item = csilk_json_array_get(ids_arr, i);
        int64_t             id = 0;
        if (item && csilk_json_is_number(item)) {
            id = (int64_t)csilk_json_number_value(item);
        } else if (item && csilk_json_is_string(item)) {
            const char* s = csilk_json_string_value(item);
            if (s && s[0]) {
                id = strtoll(s, NULL, 10);
            }
        }
        if (id <= 0 || apply_single_batch_op(pool, user_id, id, action) != 0) {
            failed++;
            csilk_json_array_append(failed_ids, csilk_json_number((double)id));
        } else {
            succeeded++;
        }
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "action", action);
    csilk_json_add_int(resp, "succeeded", succeeded);
    csilk_json_add_int(resp, "failed", failed);
    csilk_json_add_array(resp, "failed_ids", failed_ids);
    *out_data = resp;
    memory_lifecycle_usecases_priv_set_err(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

int
mf_memory_usecase_distill_session(csilk_db_pool_t* pool,
                                  int64_t          user_id,
                                  int64_t          session_id,
                                  csilk_json_t**   out_data,
                                  int*             out_code,
                                  char*            out_msg,
                                  size_t           msg_sz)
{
    if (!pool || user_id <= 0 || session_id <= 0 || !out_data) {
        memory_lifecycle_usecases_priv_set_err(
            out_code, out_msg, msg_sz, 1002, "Please provide a valid session_id");
        return -1;
    }
    ai_memory_distill_flush_pending(pool);
    csilk_json_t* sess = mf_ai_session_get(pool, user_id, session_id);
    if (!sess) {
        memory_lifecycle_usecases_priv_set_err(
            out_code, out_msg, msg_sz, 1003, "Session not found or access denied");
        return -1;
    }
    csilk_json_free(sess);

    int rc = ai_memory_distill_enqueue_session(pool, user_id, session_id);
    if (rc != 0) {
        memory_lifecycle_usecases_priv_set_err(
            out_code, out_msg, msg_sz, 500, "Distillation queue is busy, please retry later");
        return -1;
    }
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_bool(resp, "queued", true);
    csilk_json_add_int(resp, "session_id", session_id);
    *out_data = resp;
    memory_lifecycle_usecases_priv_set_err(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

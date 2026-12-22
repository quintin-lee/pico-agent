#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "common/db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
fmt_i64(int64_t v, char out[static 32])
{
    snprintf(out, 32, "%lld", (long long)v);
}

static bool
is_valid_outbox_op(const char* op)
{
    return op && (strcmp(op, "upsert") == 0 || strcmp(op, "delete") == 0 ||
                  strcmp(op, "purge_user") == 0);
}

static int64_t
parse_expires_ts_local(const char* expires_at)
{
    if (!expires_at || strlen(expires_at) < 10) {
        return 0;
    }
    int y = 0, m = 0, d = 0;
    if (sscanf(expires_at, "%d-%d-%d", &y, &m, &d) != 3) {
        return 0;
    }
    struct tm tmv = {0};
    tmv.tm_year = y - 1900;
    tmv.tm_mon = m - 1;
    tmv.tm_mday = d;
    tmv.tm_hour = 23;
    tmv.tm_min = 59;
    tmv.tm_sec = 59;
    tmv.tm_isdst = -1;
    time_t t = mktime(&tmv);
    return (t > 0) ? (int64_t)t : 0;
}

int
mf_ai_memory_outbox_enqueue(csilk_db_pool_t* pool,
                            int64_t          user_id,
                            int64_t          memory_id,
                            const char*      op,
                            const char*      payload_json)
{
    if (!pool || user_id <= 0 || !is_valid_outbox_op(op)) {
        return -1;
    }
    char uid_s[32], mid_s[32];
    fmt_i64(user_id, uid_s);
    fmt_i64(memory_id > 0 ? memory_id : 0, mid_s);
    csilk_db_pool_t* db = pool;
    db_tx_scope_t    scope;
    if (db_tx_scope_begin(db, "ai_mem_outbox_enqueue", &scope) != 0) {
        return -1;
    }
    if (memory_id > 0 && (strcmp(op, "upsert") == 0 || strcmp(op, "delete") == 0)) {
        if (csilk_db_exec_param(
                db,
                "DELETE FROM ai_memory_sync_outbox "
                "WHERE user_id = ? AND memory_id = ? AND op IN ('upsert', 'delete')",
                (const char*[]){uid_s, mid_s, NULL}) != 0) {
            db_tx_scope_rollback(db, &scope);
            return -1;
        }
    }
    int rc = csilk_db_exec_param(
        db,
        "INSERT INTO ai_memory_sync_outbox (user_id, memory_id, op, payload_json) "
        "VALUES (?, ?, ?, ?)",
        (const char*[]){uid_s, mid_s, op, payload_json ? payload_json : "", NULL});
    if (rc != 0 || db_tx_scope_commit(db, &scope) != 0) {
        db_tx_scope_rollback(db, &scope);
        return -1;
    }
    return 0;
}

csilk_json_t*
mf_ai_memory_outbox_fetch_pending(csilk_db_pool_t* pool, int limit)
{
    if (!pool) {
        return NULL;
    }
    if (limit <= 0 || limit > 128) {
        limit = 64;
    }
    return csilk_db_query_param_json_typed(
        pool,
        "SELECT id, user_id, memory_id, op, payload_json, attempts, updated_at "
        "FROM ai_memory_sync_outbox WHERE attempts < 5 ORDER BY id ASC LIMIT ?",
        (const csilk_db_param_t[]){db_param_i64(limit), csilk_db_params_end()});
}

int
mf_ai_memory_outbox_delete(csilk_db_pool_t* pool, int64_t outbox_id)
{
    if (!pool || outbox_id <= 0) {
        return -1;
    }
    char id_s[32];
    fmt_i64(outbox_id, id_s);
    return csilk_db_exec_param(
        pool, "DELETE FROM ai_memory_sync_outbox WHERE id = ?", (const char*[]){id_s, NULL});
}

int
mf_ai_memory_outbox_mark_failed(csilk_db_pool_t* pool, int64_t outbox_id, const char* err_msg)
{
    if (!pool || outbox_id <= 0) {
        return -1;
    }
    char id_s[32];
    fmt_i64(outbox_id, id_s);
    char safe_err[256] = {0};
    if (err_msg && err_msg[0]) {
        snprintf(safe_err, sizeof(safe_err), "%.240s", err_msg);
    }
    return csilk_db_exec_param(pool,
                               "UPDATE ai_memory_sync_outbox SET attempts = attempts + 1, "
                               "last_error = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                               (const char*[]){safe_err, id_s, NULL});
}

int
mf_ai_memory_outbox_enqueue_reindex_user(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return -1;
    }
    csilk_json_t* list =
        mf_ai_memory_repo_list_ex(pool, user_id, 0, false, false, NULL, "active", NULL);
    if (!list || !csilk_json_is_array(list)) {
        if (list) {
            csilk_json_free(list);
        }
        return -1;
    }
    size_t n = csilk_json_array_size(list);
    int    queued = 0;
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* row = csilk_json_array_get(list, i);
        int64_t             mid = db_get_int(row, "id");
        if (mid <= 0) {
            continue;
        }
        csilk_json_t* payload = csilk_json_object();
        csilk_json_add_int(payload, "id", mid);
        csilk_json_add_int(payload, "user_id", user_id);
        csilk_json_add_int(payload, "ledger_id", db_get_int(row, "ledger_id"));
        csilk_json_add_string(payload, "kind", csilk_json_get_string(row, "kind"));
        csilk_json_add_string(payload, "memory_key", csilk_json_get_string(row, "memory_key"));
        csilk_json_add_string(payload, "title", csilk_json_get_string(row, "title"));
        csilk_json_add_string(payload, "content", csilk_json_get_string(row, "content"));
        csilk_json_add_string(payload, "status", "active");
        csilk_json_add_int(payload, "pinned", db_get_int(row, "pinned"));
        csilk_json_add_int(payload,
                           "expires_ts",
                           parse_expires_ts_local(csilk_json_get_string(row, "expires_at")));
        size_t slen = 0;
        char*  pstr = csilk_json_serialize(payload, &slen);
        csilk_json_free(payload);
        if (pstr) {
            if (mf_ai_memory_outbox_enqueue(pool, user_id, mid, "upsert", pstr) == 0) {
                queued++;
            }
            free(pstr);
        }
    }
    csilk_json_free(list);
    return queued;
}

int
mf_ai_memory_outbox_retry_failed(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return -1;
    }
    char uid_s[32];
    fmt_i64(user_id, uid_s);
    csilk_json_t* res = csilk_db_query_param_json(
        pool,
        "UPDATE ai_memory_sync_outbox SET attempts = 0, last_error = '', "
        "updated_at = CURRENT_TIMESTAMP WHERE user_id = ? AND attempts >= 5 RETURNING id",
        (const char*[]){uid_s, NULL});
    if (!res) {
        return -1;
    }
    int cnt = (int)csilk_json_array_size(res);
    csilk_json_free(res);
    return cnt;
}

int64_t
mf_ai_memory_repo_count_stale_model(csilk_db_pool_t* pool,
                                    int64_t          user_id,
                                    const char*      current_model)
{
    if (!pool || user_id <= 0 || !current_model || !current_model[0]) {
        return 0;
    }
    char uid_s[32];
    fmt_i64(user_id, uid_s);
    csilk_json_t* rows =
        csilk_db_query_param_json(pool,
                                  "SELECT COUNT(*) AS cnt FROM ai_user_memories "
                                  "WHERE user_id = ? AND enabled = 1 AND status = 'active' "
                                  "AND embedding_dim > 0 AND embedding_model != ?",
                                  (const char*[]){uid_s, current_model, NULL});
    if (!rows) {
        return 0;
    }
    int64_t cnt = 0;
    if (csilk_json_array_size(rows) > 0) {
        cnt = db_get_int(csilk_json_array_get(rows, 0), "cnt");
    }
    csilk_json_free(rows);
    return cnt;
}

int
mf_ai_memory_repo_clear_embedded_all(csilk_db_pool_t* pool)
{
    if (!pool) {
        return -1;
    }
    if (csilk_db_exec(pool,
                      "UPDATE ai_user_memories SET embedding_model = '', embedding_dim = 0") != 0) {
        return -1;
    }
    csilk_json_t* users = csilk_db_query_json(
        pool,
        "SELECT DISTINCT user_id FROM ai_user_memories WHERE enabled = 1 AND status = 'active'");
    if (!users || !csilk_json_is_array(users)) {
        if (users) {
            csilk_json_free(users);
        }
        return 0;
    }
    int    queued = 0;
    size_t n = csilk_json_array_size(users);
    for (size_t i = 0; i < n; i++) {
        int64_t uid = db_get_int(csilk_json_array_get(users, i), "user_id");
        if (uid > 0) {
            int q = mf_ai_memory_outbox_enqueue_reindex_user(pool, uid);
            if (q > 0) {
                queued += q;
            }
        }
    }
    csilk_json_free(users);
    return queued;
}

csilk_json_t*
mf_ai_memory_repo_list_users_with_links(csilk_db_pool_t* pool, int limit)
{
    if (!pool) {
        return NULL;
    }
    if (limit <= 0 || limit > 64) {
        limit = 32;
    }
    return csilk_db_query_param_json_typed(
        pool,
        "SELECT DISTINCT user_id FROM ai_user_memories "
        "WHERE status = 'active' AND linked_entity_id > 0 "
        "ORDER BY user_id ASC LIMIT ?",
        (const csilk_db_param_t[]){db_param_i64(limit), csilk_db_params_end()});
}

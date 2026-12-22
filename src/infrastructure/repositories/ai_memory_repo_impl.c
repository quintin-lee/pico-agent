#include "common/db_params.h"
#include "infrastructure/repositories/ai_memory_repo_internal.h"

csilk_json_t*
mf_ai_memory_repo_list_ex(csilk_db_pool_t* pool,
                          int64_t          user_id,
                          int64_t          ledger_id,
                          bool             include_disabled,
                          bool             include_expired,
                          const char*      kind_filter,
                          const char*      status_filter,
                          const char*      source_filter)
{
    if (!pool || user_id <= 0) {
        return NULL;
    }
    csilk_db_pool_t* db = pool;
    char             sql[1024];
    mf_sql_builder_t qb;
    mf_sql_init(&qb, sql, sizeof(sql));
    mf_sql_append(&qb, MEMORY_SELECT_COLS "FROM ai_user_memories WHERE user_id = ? ");
    mf_sql_bind_i64(&qb, user_id);

    if (ledger_id > 0) {
        mf_sql_append(&qb, "AND ledger_id IN (0, ?) ");
        mf_sql_bind_i64(&qb, ledger_id);
    }
    if (!include_disabled) {
        mf_sql_append(&qb, "AND enabled = 1 ");
    }
    if (!include_expired) {
        char today[16];
        mf_ai_mem_local_today_str(today);
        mf_sql_append(&qb, "AND (expires_at IS NULL OR expires_at = '' OR expires_at >= ?) ");
        mf_sql_bind_str_copy(&qb, today);
    }
    if (kind_filter && kind_filter[0] && mf_ai_mem_is_valid_kind(kind_filter)) {
        mf_sql_append(&qb, "AND kind = ? ");
        mf_sql_bind_str(&qb, kind_filter);
    }
    if (status_filter && status_filter[0] && strcmp(status_filter, "all") != 0 &&
        mf_ai_mem_is_valid_status(status_filter)) {
        mf_sql_append(&qb, "AND status = ? ");
        mf_sql_bind_str(&qb, status_filter);
    }
    if (source_filter && (strcmp(source_filter, "ai") == 0 || strcmp(source_filter, "user") == 0)) {
        mf_sql_append(&qb, "AND source = ? ");
        mf_sql_bind_str(&qb, source_filter);
    }
    mf_sql_append(&qb, "ORDER BY pinned DESC, updated_at DESC, id DESC");
    if (!mf_sql_ok(&qb)) {
        return NULL;
    }

    return csilk_db_query_param_json(db, mf_sql_str(&qb), mf_sql_params(&qb));
}

csilk_json_t*
mf_ai_memory_repo_list(csilk_db_pool_t* pool,
                       int64_t          user_id,
                       int64_t          ledger_id,
                       bool             include_disabled,
                       const char*      kind_filter)
{
    return mf_ai_memory_repo_list_ex(
        pool, user_id, ledger_id, include_disabled, true, kind_filter, "active", NULL);
}

csilk_json_t*
mf_ai_memory_repo_get(csilk_db_pool_t* pool, int64_t user_id, int64_t id)
{
    if (!pool || user_id <= 0 || id <= 0) {
        return NULL;
    }
    char uid_s[32], id_s[32];
    mf_ai_mem_fmt_i64(user_id, uid_s);
    mf_ai_mem_fmt_i64(id, id_s);
    csilk_json_t* rows = csilk_db_query_param_json(
        pool,
        MEMORY_SELECT_COLS "FROM ai_user_memories WHERE id = ? AND user_id = ?",
        (const char*[]){id_s, uid_s, NULL});
    if (!rows || !csilk_json_is_array(rows) || csilk_json_array_size(rows) == 0) {
        if (rows) {
            csilk_json_free(rows);
        }
        return NULL;
    }
    csilk_json_t* copy = csilk_json_copy(csilk_json_array_get(rows, 0));
    csilk_json_free(rows);
    return copy;
}

csilk_json_t*
mf_ai_memory_repo_find_by_key(csilk_db_pool_t* pool,
                              int64_t          user_id,
                              int64_t          ledger_id,
                              const char*      memory_key)
{
    if (!pool || user_id <= 0 || !memory_key || !memory_key[0]) {
        return NULL;
    }
    if (ledger_id < 0) {
        ledger_id = 0;
    }
    char uid_s[32], lid_s[32];
    mf_ai_mem_fmt_i64(user_id, uid_s);
    mf_ai_mem_fmt_i64(ledger_id, lid_s);
    csilk_json_t* rows = csilk_db_query_param_json(
        pool,
        MEMORY_SELECT_COLS
        "FROM ai_user_memories WHERE user_id = ? AND ledger_id = ? AND memory_key = ?",
        (const char*[]){uid_s, lid_s, memory_key, NULL});
    if (!rows || !csilk_json_is_array(rows) || csilk_json_array_size(rows) == 0) {
        if (rows) {
            csilk_json_free(rows);
        }
        return NULL;
    }
    csilk_json_t* copy = csilk_json_copy(csilk_json_array_get(rows, 0));
    csilk_json_free(rows);
    return copy;
}

int
mf_ai_memory_repo_upsert_ex(csilk_db_pool_t* pool,
                            int64_t          user_id,
                            int64_t          ledger_id,
                            const char*      kind,
                            const char*      memory_key,
                            const char*      title,
                            const char*      content,
                            const char*      source,
                            int              pinned,
                            int              enabled,
                            const char*      status,
                            int              locked,
                            const char*      expires_at,
                            int64_t          source_session_id,
                            int64_t*         out_id)
{
    if (!pool || user_id <= 0 || !mf_ai_mem_is_valid_kind(kind) || !memory_key || !memory_key[0] ||
        !content || !content[0]) {
        return -1;
    }
    if (ledger_id < 0) {
        ledger_id = 0;
    }
    const char* eff_source = (source && strcmp(source, "ai") == 0) ? "ai" : "user";
    const char* eff_title = title ? title : "";
    const char* eff_status = (status && mf_ai_mem_is_valid_status(status)) ? status : "active";
    const char* eff_exp = (expires_at && expires_at[0]) ? expires_at : "";
    int         override_pin = (pinned >= 0) ? 1 : 0;
    int         eff_pinned = (pinned > 0) ? 1 : 0;
    int         eff_enabled = enabled ? 1 : 0;
    int         eff_locked = locked ? 1 : 0;
    int64_t     eff_sid = (source_session_id > 0) ? source_session_id : 0;

    csilk_db_pool_t* db = pool;
    char             uid_s[32], lid_s[32], sid_s[32];
    mf_ai_mem_fmt_i64(user_id, uid_s);
    mf_ai_mem_fmt_i64(ledger_id, lid_s);
    mf_ai_mem_fmt_i64(eff_sid, sid_s);

    db_tx_scope_t scope;
    if (db_tx_scope_begin(db, "ai_memory_upsert", &scope) != 0) {
        return -1;
    }

    csilk_json_t* ins = csilk_db_query_param_json_typed(
        db,
        "INSERT INTO ai_user_memories "
        "(user_id, ledger_id, kind, memory_key, title, content, source, pinned, enabled, "
        "status, locked, expires_at, source_session_id) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, NULLIF(?, ''), ?) "
        "ON CONFLICT(user_id, ledger_id, memory_key) DO UPDATE SET "
        "kind = EXCLUDED.kind, title = EXCLUDED.title, content = EXCLUDED.content, "
        "source = EXCLUDED.source, "
        "pinned = CASE WHEN ? = '1' THEN EXCLUDED.pinned ELSE ai_user_memories.pinned END, "
        "enabled = EXCLUDED.enabled, "
        "status = EXCLUDED.status, "
        "locked = CASE WHEN EXCLUDED.locked = 1 THEN 1 ELSE ai_user_memories.locked END, "
        "expires_at = EXCLUDED.expires_at, "
        "source_session_id = CASE WHEN EXCLUDED.source_session_id > 0 "
        "THEN EXCLUDED.source_session_id ELSE ai_user_memories.source_session_id END, "
        "archive_reason = '', merged_into_id = 0, "
        "updated_at = CURRENT_TIMESTAMP "
        "RETURNING id",
        (const csilk_db_param_t[]){db_param_text(uid_s),
                                   db_param_text(lid_s),
                                   db_param_text(kind),
                                   db_param_text(memory_key),
                                   db_param_text(eff_title),
                                   db_param_text(content),
                                   db_param_text(eff_source),
                                   db_param_i64(eff_pinned),
                                   db_param_i64(eff_enabled),
                                   db_param_text(eff_status),
                                   db_param_i64(eff_locked),
                                   db_param_text(eff_exp),
                                   db_param_text(sid_s),
                                   db_param_i64(override_pin),
                                   csilk_db_params_end()});
    int     rc = 0;
    int64_t new_id = 0;
    if (ins) {
        if (csilk_json_array_size(ins) > 0) {
            new_id = db_get_int(csilk_json_array_get(ins, 0), "id");
        }
        csilk_json_free(ins);
    }
    if (new_id <= 0) {
        rc = -1;
    } else if (out_id) {
        *out_id = new_id;
    }

    if (rc != 0) {
        db_tx_scope_rollback(db, &scope);
        return -1;
    }
    if (db_tx_scope_commit(db, &scope) != 0) {
        db_tx_scope_rollback(db, &scope);
        return -1;
    }
    return 0;
}

int
mf_ai_memory_repo_upsert(csilk_db_pool_t* pool,
                         int64_t          user_id,
                         int64_t          ledger_id,
                         const char*      kind,
                         const char*      memory_key,
                         const char*      title,
                         const char*      content,
                         const char*      source,
                         int              pinned,
                         int              enabled,
                         int64_t*         out_id)
{
    return mf_ai_memory_repo_upsert_ex(pool,
                                       user_id,
                                       ledger_id,
                                       kind,
                                       memory_key,
                                       title,
                                       content,
                                       source,
                                       pinned,
                                       enabled,
                                       "active",
                                       0,
                                       NULL,
                                       0,
                                       out_id);
}

int
mf_ai_memory_repo_update_ex(csilk_db_pool_t* pool,
                            int64_t          user_id,
                            int64_t          id,
                            int64_t          ledger_id,
                            const char*      kind,
                            const char*      title,
                            const char*      content,
                            int              pinned,
                            int              enabled,
                            int              locked,
                            const char*      status,
                            const char*      expires_at,
                            bool             clear_expires_at)
{
    if (!pool || user_id <= 0 || id <= 0) {
        return -1;
    }
    if (kind && kind[0] && !mf_ai_mem_is_valid_kind(kind)) {
        return -1;
    }
    if (status && status[0] && !mf_ai_mem_is_valid_status(status)) {
        return -1;
    }

    char             sql[1024];
    mf_sql_builder_t qb;
    mf_sql_init(&qb, sql, sizeof(sql));
    bool has_set = false;
    mf_sql_append(&qb, "UPDATE ai_user_memories SET ");
    mf_sql_set_raw(&qb, &has_set, "updated_at = CURRENT_TIMESTAMP");
    if (ledger_id >= 0) {
        mf_sql_set_i64(&qb, &has_set, "ledger_id", ledger_id);
    }
    if (kind && kind[0]) {
        mf_sql_set_str(&qb, &has_set, "kind", kind);
    }
    if (title) {
        mf_sql_set_str(&qb, &has_set, "title", title);
    }
    if (content && content[0]) {
        mf_sql_set_str(&qb, &has_set, "content", content);
    }
    if (pinned >= 0) {
        mf_sql_set_i64(&qb, &has_set, "pinned", pinned ? 1 : 0);
    }
    if (enabled >= 0) {
        mf_sql_set_i64(&qb, &has_set, "enabled", enabled ? 1 : 0);
    }
    if (locked >= 0) {
        mf_sql_set_i64(&qb, &has_set, "locked", locked ? 1 : 0);
    }
    if (status && status[0]) {
        mf_sql_set_str(&qb, &has_set, "status", status);
    }
    if (clear_expires_at) {
        mf_sql_set_raw(&qb, &has_set, "expires_at = NULL");
    } else if (expires_at) {
        mf_sql_set_raw(&qb, &has_set, "expires_at = NULLIF(?, '')");
        mf_sql_bind_str(&qb, expires_at);
    }
    mf_sql_append(&qb, " WHERE id = ? AND user_id = ? RETURNING id");
    mf_sql_bind_i64(&qb, id);
    mf_sql_bind_i64(&qb, user_id);
    if (!mf_sql_ok(&qb)) {
        return -1;
    }
    csilk_json_t* r = csilk_db_query_param_json(pool, mf_sql_str(&qb), mf_sql_params(&qb));
    if (!r) {
        return -1;
    }
    int affected = (int)csilk_json_array_size(r);
    csilk_json_free(r);
    return affected > 0 ? 0 : -1;
}

int
mf_ai_memory_repo_update(csilk_db_pool_t* pool,
                         int64_t          user_id,
                         int64_t          id,
                         const char*      kind,
                         const char*      title,
                         const char*      content,
                         int              pinned,
                         int              enabled)
{
    return mf_ai_memory_repo_update_ex(
        pool, user_id, id, -1, kind, title, content, pinned, enabled, -1, NULL, NULL, false);
}

int
mf_ai_memory_repo_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id)
{
    if (!pool || user_id <= 0 || id <= 0) {
        return -1;
    }
    char uid_s[32], id_s[32];
    mf_ai_mem_fmt_i64(user_id, uid_s);
    mf_ai_mem_fmt_i64(id, id_s);
    csilk_json_t* res = csilk_db_query_param_json(
        pool,
        "DELETE FROM ai_user_memories WHERE id = ? AND user_id = ? RETURNING id",
        (const char*[]){id_s, uid_s, NULL});
    if (!res) {
        return -1;
    }
    int deleted = csilk_json_array_size(res) > 0 ? 0 : -1;
    csilk_json_free(res);
    return deleted;
}

int
mf_ai_memory_repo_delete_by_key(csilk_db_pool_t* pool,
                                int64_t          user_id,
                                int64_t          ledger_id,
                                const char*      memory_key,
                                int64_t*         out_deleted_id)
{
    if (!pool || user_id <= 0 || !memory_key || !memory_key[0]) {
        return -1;
    }
    char uid_s[32], lid_s[32];
    mf_ai_mem_fmt_i64(user_id, uid_s);
    mf_ai_mem_fmt_i64(ledger_id < 0 ? 0 : ledger_id, lid_s);

    csilk_json_t* res = csilk_db_query_param_json(
        pool,
        "DELETE FROM ai_user_memories WHERE user_id = ? AND ledger_id = ? AND memory_key = ? "
        "RETURNING id",
        (const char*[]){uid_s, lid_s, memory_key, NULL});
    if (!res) {
        return -1;
    }
    int64_t did = 0;
    if (csilk_json_array_size(res) > 0) {
        did = db_get_int(csilk_json_array_get(res, 0), "id");
    }
    csilk_json_free(res);
    if (out_deleted_id) {
        *out_deleted_id = did;
    }
    return did > 0 ? 0 : -1;
}

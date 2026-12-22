#include "common/db_params.h"
#include "infrastructure/repositories/ai_memory_repo_internal.h"

int64_t
mf_ai_memory_repo_count(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return -1;
    }
    char uid_s[32];
    mf_ai_mem_fmt_i64(user_id, uid_s);
    csilk_json_t* rows = csilk_db_query_param_json(
        pool,
        "SELECT COUNT(*) AS cnt FROM ai_user_memories WHERE user_id = ? AND status != 'archived'",
        (const char*[]){uid_s, NULL});
    if (!rows) {
        return -1;
    }
    int64_t cnt = 0;
    if (csilk_json_array_size(rows) > 0) {
        cnt = db_get_int(csilk_json_array_get(rows, 0), "cnt");
    }
    csilk_json_free(rows);
    return cnt;
}

int
mf_ai_memory_repo_record_hits(csilk_db_pool_t* pool,
                              int64_t          user_id,
                              const int64_t*   ids,
                              size_t           count)
{
    if (!pool || user_id <= 0 || !ids || count == 0) {
        return 0;
    }
    size_t           n = count > 32 ? 32 : count;
    char             sql[1024];
    mf_sql_builder_t qb;
    mf_sql_init(&qb, sql, sizeof(sql));
    mf_sql_append(&qb,
                  "UPDATE ai_user_memories SET hit_count = hit_count + 1, "
                  "last_hit_at = CURRENT_TIMESTAMP WHERE user_id = ? AND id IN ");
    mf_sql_bind_i64(&qb, user_id);
    mf_sql_append_in_i64(&qb, ids, (int)n);
    if (!mf_sql_ok(&qb)) {
        return -1;
    }
    return csilk_db_exec_param(pool, mf_sql_str(&qb), mf_sql_params(&qb));
}

int
mf_ai_memory_repo_mark_embedded(csilk_db_pool_t* pool,
                                int64_t          memory_id,
                                const char*      model,
                                int              dim)
{
    if (!pool || memory_id <= 0) {
        return -1;
    }
    char id_s[32];
    mf_ai_mem_fmt_i64(memory_id, id_s);
    return csilk_db_exec_param_typed(
        pool,
        "UPDATE ai_user_memories SET embedding_model = ?, embedding_dim = ? WHERE id = ?",
        (const csilk_db_param_t[]){db_param_text(model ? model : ""),
                                   db_param_i64(dim > 0 ? dim : 0),
                                   db_param_text(id_s),
                                   csilk_db_params_end()});
}

int
mf_ai_memory_repo_vector_stats_ex(csilk_db_pool_t* pool,
                                  int64_t          user_id,
                                  int64_t*         out_active,
                                  int64_t*         out_indexed,
                                  int64_t*         out_pending_outbox,
                                  int64_t*         out_failed_outbox)
{
    if (!pool || user_id <= 0) {
        return -1;
    }
    char uid_s[32];
    mf_ai_mem_fmt_i64(user_id, uid_s);

    if (out_active || out_indexed) {
        csilk_json_t* r1 = csilk_db_query_param_json(
            pool,
            "SELECT COUNT(*) AS total_cnt, "
            "SUM(CASE WHEN embedding_dim > 0 THEN 1 ELSE 0 END) AS idx_cnt "
            "FROM ai_user_memories WHERE user_id = ? AND enabled = 1 AND status = 'active'",
            (const char*[]){uid_s, NULL});
        if (r1 && csilk_json_array_size(r1) > 0) {
            const csilk_json_t* row = csilk_json_array_get(r1, 0);
            if (out_active) {
                *out_active = db_get_int(row, "total_cnt");
            }
            if (out_indexed) {
                *out_indexed = db_get_int(row, "idx_cnt");
            }
        }
        if (r1) {
            csilk_json_free(r1);
        }
    }

    if (out_pending_outbox || out_failed_outbox) {
        if (out_pending_outbox) {
            *out_pending_outbox = 0;
        }
        if (out_failed_outbox) {
            *out_failed_outbox = 0;
        }
        csilk_json_t* r2 = csilk_db_query_param_json(
            pool,
            "SELECT SUM(CASE WHEN attempts < 5 THEN 1 ELSE 0 END) AS pending_cnt, "
            "SUM(CASE WHEN attempts >= 5 THEN 1 ELSE 0 END) AS failed_cnt "
            "FROM ai_memory_sync_outbox WHERE user_id = ?",
            (const char*[]){uid_s, NULL});
        if (r2 && csilk_json_array_size(r2) > 0) {
            const csilk_json_t* row = csilk_json_array_get(r2, 0);
            if (out_pending_outbox) {
                *out_pending_outbox = db_get_int(row, "pending_cnt");
            }
            if (out_failed_outbox) {
                *out_failed_outbox = db_get_int(row, "failed_cnt");
            }
        }
        if (r2) {
            csilk_json_free(r2);
        }
    }
    return 0;
}

int
mf_ai_memory_repo_vector_stats(csilk_db_pool_t* pool,
                               int64_t          user_id,
                               int64_t*         out_active,
                               int64_t*         out_indexed,
                               int64_t*         out_pending_outbox)
{
    return mf_ai_memory_repo_vector_stats_ex(
        pool, user_id, out_active, out_indexed, out_pending_outbox, NULL);
}

int
mf_ai_memory_repo_last_embedded_dim(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return 0;
    }
    char uid_s[32];
    mf_ai_mem_fmt_i64(user_id, uid_s);
    csilk_json_t* r = csilk_db_query_param_json(
        pool,
        "SELECT COALESCE(MAX(embedding_dim), 0) AS max_dim "
        "FROM ai_user_memories WHERE user_id = ? AND status = 'active' AND embedding_dim > 0",
        (const char*[]){uid_s, NULL});
    int dim = 0;
    if (r && csilk_json_array_size(r) > 0) {
        dim = (int)db_get_int(csilk_json_array_get(r, 0), "max_dim");
    }
    if (r) {
        csilk_json_free(r);
    }
    return dim;
}

static int
archive_expired_scoped(csilk_db_pool_t* pool,
                       int64_t          user_id,
                       int64_t*         out_user_ids,
                       int64_t*         out_mem_ids,
                       size_t           max_rows,
                       size_t*          out_cnt)
{
    if (out_cnt) {
        *out_cnt = 0;
    }
    if (!pool || max_rows == 0) {
        return -1;
    }
    char today[16];
    mf_ai_mem_local_today_str(today);
    size_t capped_rows = (max_rows == 0 || max_rows > 60) ? 60 : max_rows;

    csilk_json_t* rows = NULL;
    if (user_id > 0) {
        char uid_s[32];
        mf_ai_mem_fmt_i64(user_id, uid_s);
        rows = csilk_db_query_param_json_typed(
            pool,
            "SELECT id, user_id FROM ai_user_memories "
            "WHERE user_id = ? AND status = 'active' AND expires_at IS NOT NULL "
            "AND expires_at != '' AND expires_at < ? LIMIT ?",
            (const csilk_db_param_t[]){db_param_text(uid_s),
                                       db_param_text(today),
                                       db_param_i64((int64_t)(capped_rows)),
                                       csilk_db_params_end()});
    } else {
        rows = csilk_db_query_param_json_typed(
            pool,
            "SELECT id, user_id FROM ai_user_memories "
            "WHERE status = 'active' AND expires_at IS NOT NULL AND expires_at != '' "
            "AND expires_at < ? LIMIT ?",
            (const csilk_db_param_t[]){
                db_param_text(today), db_param_i64((int64_t)(capped_rows)), csilk_db_params_end()});
    }
    if (!rows || !csilk_json_is_array(rows)) {
        if (rows) {
            csilk_json_free(rows);
        }
        return 0;
    }
    size_t n = csilk_json_array_size(rows);
    if (n == 0) {
        csilk_json_free(rows);
        return 0;
    }
    int64_t ids[64];
    size_t  cnt = 0;
    for (size_t i = 0; i < n && cnt < capped_rows; i++) {
        const csilk_json_t* r = csilk_json_array_get(rows, i);
        int64_t             mid = r ? db_get_int(r, "id") : 0;
        int64_t             uid = r ? db_get_int(r, "user_id") : 0;
        if (mid > 0 && uid > 0) {
            ids[cnt] = mid;
            if (out_mem_ids) {
                out_mem_ids[cnt] = mid;
            }
            if (out_user_ids) {
                out_user_ids[cnt] = uid;
            }
            cnt++;
        }
    }
    csilk_json_free(rows);
    if (cnt == 0) {
        return 0;
    }
    char             sql[1024];
    mf_sql_builder_t qb;
    mf_sql_init(&qb, sql, sizeof(sql));
    if (user_id > 0) {
        mf_sql_append(&qb,
                      "UPDATE ai_user_memories SET status = 'archived', updated_at = "
                      "CURRENT_TIMESTAMP WHERE user_id = ? AND id IN ");
        mf_sql_bind_i64(&qb, user_id);
    } else {
        mf_sql_append(&qb,
                      "UPDATE ai_user_memories SET status = 'archived', updated_at = "
                      "CURRENT_TIMESTAMP WHERE id IN ");
    }
    mf_sql_append_in_i64(&qb, ids, (int)cnt);
    mf_sql_append(&qb,
                  " AND status = 'active' AND expires_at IS NOT NULL AND expires_at != '' "
                  "AND expires_at < ?");
    mf_sql_bind_str(&qb, today);
    if (!mf_sql_ok(&qb) || csilk_db_exec_param(pool, mf_sql_str(&qb), mf_sql_params(&qb)) != 0) {
        return -1;
    }
    if (out_cnt) {
        *out_cnt = cnt;
    }
    return 0;
}

int
mf_ai_memory_repo_archive_expired(csilk_db_pool_t* pool,
                                  int64_t*         out_user_ids,
                                  int64_t*         out_mem_ids,
                                  size_t           max_rows,
                                  size_t*          out_cnt)
{
    return archive_expired_scoped(pool, 0, out_user_ids, out_mem_ids, max_rows, out_cnt);
}

int
mf_ai_memory_repo_archive_expired_for_user(
    csilk_db_pool_t* pool, int64_t user_id, int64_t* out_mem_ids, size_t max_rows, size_t* out_cnt)
{
    if (user_id <= 0) {
        if (out_cnt) {
            *out_cnt = 0;
        }
        return -1;
    }
    return archive_expired_scoped(pool, user_id, NULL, out_mem_ids, max_rows, out_cnt);
}

int
mf_ai_memory_repo_status_counts(csilk_db_pool_t* pool,
                                int64_t          user_id,
                                int64_t          ledger_id,
                                int64_t*         out_active,
                                int64_t*         out_candidate,
                                int64_t*         out_archived)
{
    if (out_active) {
        *out_active = 0;
    }
    if (out_candidate) {
        *out_candidate = 0;
    }
    if (out_archived) {
        *out_archived = 0;
    }
    if (!pool || user_id <= 0) {
        return -1;
    }

    char             sql[512];
    mf_sql_builder_t qb;
    mf_sql_init(&qb, sql, sizeof(sql));
    mf_sql_append(&qb,
                  "SELECT "
                  "COALESCE(SUM(CASE WHEN status = 'active' THEN 1 ELSE 0 END), 0) AS active_cnt, "
                  "COALESCE(SUM(CASE WHEN status = 'candidate' THEN 1 ELSE 0 END), 0) AS "
                  "candidate_cnt, "
                  "COALESCE(SUM(CASE WHEN status = 'archived' THEN 1 ELSE 0 END), 0) AS "
                  "archived_cnt "
                  "FROM ai_user_memories WHERE user_id = ? ");
    mf_sql_bind_i64(&qb, user_id);
    if (ledger_id > 0) {
        mf_sql_append(&qb, "AND ledger_id IN (0, ?) ");
        mf_sql_bind_i64(&qb, ledger_id);
    }
    if (!mf_sql_ok(&qb)) {
        return -1;
    }

    csilk_json_t* rows = csilk_db_query_param_json(pool, mf_sql_str(&qb), mf_sql_params(&qb));
    if (!rows) {
        return -1;
    }
    if (csilk_json_array_size(rows) > 0) {
        const csilk_json_t* row = csilk_json_array_get(rows, 0);
        if (out_active) {
            *out_active = db_get_int(row, "active_cnt");
        }
        if (out_candidate) {
            *out_candidate = db_get_int(row, "candidate_cnt");
        }
        if (out_archived) {
            *out_archived = db_get_int(row, "archived_cnt");
        }
    }
    csilk_json_free(rows);
    return 0;
}

int
mf_ai_memory_repo_update_link_stale(csilk_db_pool_t* pool,
                                    int64_t          user_id,
                                    int64_t          id,
                                    bool             update_link,
                                    const char*      entity_type,
                                    int64_t          entity_id,
                                    bool             update_stale,
                                    const char*      stale_reason)
{
    if (!pool || user_id <= 0 || id <= 0) {
        return -1;
    }
    if (!update_link && !update_stale) {
        return 0;
    }

    char             sql[512];
    mf_sql_builder_t qb;
    mf_sql_init(&qb, sql, sizeof(sql));
    mf_sql_append(&qb, "UPDATE ai_user_memories SET ");

    bool first = true;
    if (update_link) {
        const char* et = (entity_type && entity_type[0] && entity_id > 0) ? entity_type : "";
        int64_t     eid = (entity_type && entity_type[0] && entity_id > 0) ? entity_id : 0;
        mf_sql_append(&qb, "linked_entity_type = ?, linked_entity_id = ?");
        mf_sql_bind_str(&qb, et);
        mf_sql_bind_i64(&qb, eid);
        first = false;
    }
    if (update_stale) {
        if (!first) {
            mf_sql_append(&qb, ", ");
        }
        mf_sql_append(&qb, "stale_reason = ?");
        mf_sql_bind_str(&qb, stale_reason ? stale_reason : "");
        first = false;
    }
    if (first) {
        return 0;
    }
    mf_sql_append(&qb, ", updated_at = CURRENT_TIMESTAMP WHERE id = ? AND user_id = ?");
    mf_sql_bind_i64(&qb, id);
    mf_sql_bind_i64(&qb, user_id);
    if (!mf_sql_ok(&qb)) {
        return -1;
    }
    return csilk_db_exec_param(pool, mf_sql_str(&qb), mf_sql_params(&qb));
}

int
mf_ai_memory_repo_archive_with_meta(csilk_db_pool_t* pool,
                                    int64_t          user_id,
                                    int64_t          id,
                                    const char*      archive_reason,
                                    int64_t          merged_into_id)
{
    if (!pool || user_id <= 0 || id <= 0) {
        return -1;
    }
    char mid_s[32], target_s[32], uid_s[32];
    mf_ai_mem_fmt_i64(id, mid_s);
    mf_ai_mem_fmt_i64(merged_into_id > 0 ? merged_into_id : 0, target_s);
    mf_ai_mem_fmt_i64(user_id, uid_s);
    return csilk_db_exec_param(
        pool,
        "UPDATE ai_user_memories SET status = 'archived', "
        "archive_reason = ?, merged_into_id = ?, "
        "updated_at = CURRENT_TIMESTAMP "
        "WHERE id = ? AND user_id = ? AND status != 'archived'",
        (const char*[]){archive_reason ? archive_reason : "", target_s, mid_s, uid_s, NULL});
}

int
mf_ai_memory_repo_clear_archive_meta(csilk_db_pool_t* pool, int64_t user_id, int64_t id)
{
    if (!pool || user_id <= 0 || id <= 0) {
        return -1;
    }
    char mid_s[32], uid_s[32];
    mf_ai_mem_fmt_i64(id, mid_s);
    mf_ai_mem_fmt_i64(user_id, uid_s);
    return csilk_db_exec_param(
        pool,
        "UPDATE ai_user_memories SET archive_reason = '', merged_into_id = 0 "
        "WHERE id = ? AND user_id = ?",
        (const char*[]){mid_s, uid_s, NULL});
}

int
mf_ai_memory_repo_add_hits(csilk_db_pool_t* pool, int64_t user_id, int64_t id, int64_t delta_hits)
{
    if (!pool || user_id <= 0 || id <= 0) {
        return -1;
    }
    if (delta_hits <= 0) {
        return 0;
    }
    char delta_s[32], mid_s[32], uid_s[32];
    mf_ai_mem_fmt_i64(delta_hits, delta_s);
    mf_ai_mem_fmt_i64(id, mid_s);
    mf_ai_mem_fmt_i64(user_id, uid_s);
    return csilk_db_exec_param(pool,
                               "UPDATE ai_user_memories SET hit_count = hit_count + ? "
                               "WHERE id = ? AND user_id = ?",
                               (const char*[]){delta_s, mid_s, uid_s, NULL});
}

csilk_json_t*
mf_ai_memory_repo_list_consolidation_users_after(csilk_db_pool_t* pool,
                                                 int64_t          after_user_id,
                                                 int              limit)
{
    if (!pool) {
        return NULL;
    }
    if (limit <= 0 || limit > 64) {
        limit = 32;
    }
    char uid_s[32];
    mf_ai_mem_fmt_i64(after_user_id > 0 ? after_user_id : 0, uid_s);
    return csilk_db_query_param_json_typed(
        pool,
        "SELECT DISTINCT user_id FROM ai_user_memories "
        "WHERE status IN ('active', 'candidate') AND user_id > ? "
        "ORDER BY user_id ASC LIMIT ?",
        (const csilk_db_param_t[]){
            db_param_text(uid_s), db_param_i64(limit), csilk_db_params_end()});
}

csilk_json_t*
mf_ai_memory_repo_list_consolidation_users(csilk_db_pool_t* pool, int limit)
{
    return mf_ai_memory_repo_list_consolidation_users_after(pool, 0, limit);
}

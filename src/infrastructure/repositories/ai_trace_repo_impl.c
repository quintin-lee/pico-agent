/** @file ai_trace_repo_impl.c @brief AI trace repository implementation with inlined SQL
 *  Note: tags/nested columns are always string scalars at the DB layer and must be csilk_json_parse'd once (see db.c:122)
 */

#include "infrastructure/repositories/ai_trace_repo_impl.h"
#include "csilk/core/server/server.h"
#include "common/db.h"
#include "common/sql_builder.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static void
uid_str(int64_t uid, char out[static 32])
{
    snprintf(out, 32, "%lld", (long long)uid);
}

csilk_json_t*
mf_ai_trace_list(csilk_db_pool_t* pool,
                 int64_t          user_id,
                 int64_t          page,
                 int64_t          page_size,
                 const char*      provider,
                 const char*      model,
                 int64_t*         total)
{
    mf_sql_clause_t where;
    mf_sql_clause_init(&where);
    mf_sql_clause_append(&where, "WHERE user_id=?");
    mf_sql_clause_bind_i64(&where, user_id);
    if (provider && provider[0]) {
        mf_sql_clause_append(&where, " AND provider=?");
        mf_sql_clause_bind_str(&where, provider);
    }
    if (model && model[0]) {
        mf_sql_clause_append(&where, " AND model=?");
        mf_sql_clause_bind_str(&where, model);
    }
    if (!mf_sql_clause_ok(&where)) {
        return NULL;
    }

    char             cnt_buf[512], list_buf[1024];
    mf_sql_builder_t cnt_qb, list_qb;
    mf_sql_init(&cnt_qb, cnt_buf, sizeof(cnt_buf));
    mf_sql_init(&list_qb, list_buf, sizeof(list_buf));

    mf_sql_append(&cnt_qb, "SELECT COUNT(*) as cnt FROM ai_traces ");
    mf_sql_append_clause(&cnt_qb, &where);

    const char* fp_t = db_is_postgres() ? "DOUBLE PRECISION" : "REAL";
    mf_sql_appendf(&list_qb,
                   "SELECT id, user_id, session_id, provider, model, "
                   "prompt_tokens, completion_tokens, total_tokens, "
                   "latency_ms, first_token_ms, "
                   "COALESCE(CAST(tokens_per_sec AS %s), 0.0) as tokens_per_sec, "
                   "COALESCE(CAST(cost_usd AS %s), 0.0) as cost_usd, "
                   "COALESCE(CAST(temperature AS %s), 0.0) as temperature, "
                   "COALESCE(CAST(max_tokens AS INTEGER), 0) as max_tokens, "
                   "COALESCE(CAST(top_p AS %s), 0.0) as top_p, "
                   "status, "
                   "CASE WHEN status = 'ok' THEN '' ELSE COALESCE(error_message, '') END as "
                   "error_message, created_at "
                   "FROM ai_traces ",
                   fp_t,
                   fp_t,
                   fp_t,
                   fp_t);
    mf_sql_append_clause(&list_qb, &where);
    if (page < 1) {
        page = 1;
    }
    if (page_size < 1 || page_size > 500) {
        page_size = (page_size < 1) ? 20 : 500;
    }
    mf_sql_append(&list_qb, " ORDER BY created_at DESC, id DESC LIMIT ? OFFSET ?");
    mf_sql_bind_i64(&list_qb, page_size);
    mf_sql_bind_i64(&list_qb, (page - 1) * page_size);

    if (!mf_sql_ok(&cnt_qb) || !mf_sql_ok(&list_qb)) {
        return NULL;
    }

    csilk_json_t* cnt =
        csilk_db_query_param_json(pool, mf_sql_str(&cnt_qb), mf_sql_params(&cnt_qb));
    if (total) {
        *total = 0;
        if (cnt && csilk_json_array_size(cnt) > 0) {
            *total = db_get_int(csilk_json_array_get(cnt, 0), "cnt");
        }
    }
    csilk_json_free(cnt);

    CSILK_LOG_I("mf_ai_trace_list: user_id=%lld page=%lld page_size=%lld total=%lld",
                (long long)user_id,
                (long long)page,
                (long long)page_size,
                (long long)(total ? *total : 0));
    return csilk_db_query_param_json(pool, mf_sql_str(&list_qb), mf_sql_params(&list_qb));
}

csilk_json_t*
mf_ai_trace_get(csilk_db_pool_t* pool, int64_t user_id, int64_t id)
{
    char uid[32];
    uid_str(user_id, uid);
    CSILK_LOG_I("mf_ai_trace_get: user_id=%lld id=%lld", (long long)user_id, (long long)id);
    const char* get_sql =
        db_is_postgres()
            ? "SELECT id, user_id, session_id, provider, model, "
              "input_messages, output_content, system_prompt, "
              "prompt_tokens, completion_tokens, total_tokens, "
              "latency_ms, first_token_ms, "
              "COALESCE(CAST(tokens_per_sec AS DOUBLE PRECISION), 0.0) as tokens_per_sec, "
              "COALESCE(CAST(cost_usd AS DOUBLE PRECISION), 0.0) as cost_usd, "
              "COALESCE(CAST(temperature AS DOUBLE PRECISION), 0.0) as temperature, "
              "COALESCE(CAST(max_tokens AS INTEGER), 0) as max_tokens, "
              "COALESCE(CAST(top_p AS DOUBLE PRECISION), 0.0) as top_p, "
              "status, "
              "CASE WHEN status = 'ok' THEN '' ELSE COALESCE(error_message, '') END as "
              "error_message, metadata, created_at "
              "FROM ai_traces WHERE id=? AND user_id=?"
            : "SELECT id, user_id, session_id, provider, model, "
              "input_messages, output_content, system_prompt, "
              "prompt_tokens, completion_tokens, total_tokens, "
              "latency_ms, first_token_ms, "
              "COALESCE(CAST(tokens_per_sec AS REAL), 0.0) as tokens_per_sec, "
              "COALESCE(CAST(cost_usd AS REAL), 0.0) as cost_usd, "
              "COALESCE(CAST(temperature AS REAL), 0.0) as temperature, "
              "COALESCE(CAST(max_tokens AS INTEGER), 0) as max_tokens, "
              "COALESCE(CAST(top_p AS REAL), 0.0) as top_p, "
              "status, "
              "CASE WHEN status = 'ok' THEN '' ELSE COALESCE(error_message, '') END as "
              "error_message, metadata, created_at "
              "FROM ai_traces WHERE id=? AND user_id=?";
    csilk_json_t* r = csilk_db_query_param_json_typed(
        pool,
        get_sql,
        (const csilk_db_param_t[]){db_param_i64(id), db_param_text(uid), csilk_db_params_end()});
    if (!r || csilk_json_array_size(r) == 0) {
        CSILK_LOG_W(
            "mf_ai_trace_get: not found user_id=%lld id=%lld", (long long)user_id, (long long)id);
        csilk_json_free(r);
        return NULL;
    }
    return r;
}

csilk_json_t*
mf_ai_trace_stats(csilk_db_pool_t* pool, int64_t user_id)
{
    char uid[32];
    uid_str(user_id, uid);

    CSILK_LOG_I("mf_ai_trace_stats: user_id=%lld", (long long)user_id);
    const char* stats_sql =
        db_is_postgres()
            ? "SELECT COUNT(*) as total_traces, "
              "COALESCE(SUM(total_tokens), 0) as total_tokens, "
              "COALESCE(AVG(CAST(latency_ms AS DOUBLE PRECISION)), 0.0) as avg_latency_ms, "
              "COALESCE(AVG(CAST(first_token_ms AS DOUBLE PRECISION)), 0.0) as avg_first_token_ms, "
              "COALESCE(AVG(CAST(tokens_per_sec AS DOUBLE PRECISION)), 0.0) as avg_tokens_per_sec, "
              "COALESCE(SUM(CAST(cost_usd AS DOUBLE PRECISION)), 0.0) as total_cost_usd "
              "FROM ai_traces WHERE user_id=?"
            : "SELECT COUNT(*) as total_traces, "
              "COALESCE(SUM(total_tokens), 0) as total_tokens, "
              "COALESCE(AVG(latency_ms), 0.0) as avg_latency_ms, "
              "COALESCE(AVG(first_token_ms), 0.0) as avg_first_token_ms, "
              "COALESCE(AVG(CAST(tokens_per_sec AS REAL)), 0.0) as avg_tokens_per_sec, "
              "COALESCE(SUM(CAST(cost_usd AS REAL)), 0.0) as total_cost_usd "
              "FROM ai_traces WHERE user_id=?";
    return csilk_db_query_param_json(pool, stats_sql, (const char*[]){uid, NULL});
}

int64_t
mf_ai_trace_save(csilk_db_pool_t* pool, ai_trace_t* t)
{
    if (!pool || !t || t->user_id <= 0) {
        return 0;
    }
    if (t->id > 0) {
        return t->id;
    }

    char uid[32] = {0}, sid[32] = {0}, pt[32] = {0}, ct[32] = {0}, tt[32] = {0};
    char lat[32] = {0}, ftt[32] = {0}, tps[64] = {0}, cost[64] = {0};
    char temp[32] = {0}, mtt[32] = {0}, tp[32] = {0};

    snprintf(uid, sizeof(uid), "%lld", (long long)t->user_id);

    csilk_json_t* uchk = csilk_db_query_param_json(
        pool, "SELECT 1 AS hit FROM users WHERE id=? LIMIT 1", (const char*[]){uid, NULL});
    int user_exists = (uchk && csilk_json_array_size(uchk) > 0);
    if (uchk) {
        csilk_json_free(uchk);
    }
    if (!user_exists) {
        CSILK_LOG_W("mf_ai_trace_save: user_id=%lld not found in users, skipping trace save",
                    (long long)t->user_id);
        return 0;
    }

    snprintf(sid, sizeof(sid), "%lld", (long long)t->session_id);
    snprintf(pt, sizeof(pt), "%d", t->prompt_tokens);
    snprintf(ct, sizeof(ct), "%d", t->completion_tokens);
    snprintf(tt, sizeof(tt), "%d", t->total_tokens);
    snprintf(lat, sizeof(lat), "%ld", t->latency_ms);
    snprintf(ftt, sizeof(ftt), "%ld", t->first_token_ms);
    snprintf(tps, sizeof(tps), "%.2f", t->tokens_per_sec);
    snprintf(cost, sizeof(cost), "%.6f", t->cost_usd);
    snprintf(temp, sizeof(temp), "%.2f", t->temperature);
    snprintf(mtt, sizeof(mtt), "%d", t->max_tokens);
    snprintf(tp, sizeof(tp), "%.2f", t->top_p);

    char*         meta_final = NULL;
    size_t        meta_len = 0;
    csilk_json_t* meta_obj = NULL;
    if (t->metadata && t->metadata[0] && strcmp(t->metadata, "{}") != 0) {
        csilk_json_t* parsed_meta = csilk_json_parse(t->metadata);
        if (parsed_meta) {
            if (csilk_json_is_object(parsed_meta)) {
                meta_obj = csilk_json_copy(parsed_meta);
            }
            csilk_json_free(parsed_meta);
        }
    }
    if (!meta_obj) {
        meta_obj = csilk_json_object();
    }
    if (t->tool_spans[0] && meta_obj) {
        csilk_json_t* spans = csilk_json_parse(t->tool_spans);
        if (spans) {
            if (!csilk_json_add_object(meta_obj, "tool_spans", spans)) {
                csilk_json_free(spans);
            }
        }
    }
    meta_final = meta_obj ? csilk_json_serialize(meta_obj, &meta_len) : NULL;
    if (meta_obj) {
        csilk_json_free(meta_obj);
    }
    if (!meta_final) {
        meta_final = strdup("{}");
    }

    const char* sql =
        "INSERT INTO ai_traces "
        "(user_id, session_id, provider, model, input_messages, output_content, "
        "system_prompt, prompt_tokens, completion_tokens, total_tokens, "
        "latency_ms, first_token_ms, tokens_per_sec, cost_usd, "
        "temperature, max_tokens, top_p, status, error_message, metadata) "
        "VALUES (?, NULLIF(CAST(NULLIF(?, '') AS BIGINT), 0), ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?) "
        "RETURNING id";

    const char* err_msg = (strcmp(t->status, "ok") == 0)
                              ? ""
                              : ((t->error_message && t->error_message[0]) ? t->error_message : "");

    const char* params[] = {uid,
                            sid,
                            t->provider[0] ? t->provider : "",
                            t->model[0] ? t->model : "",
                            (t->input_messages && t->input_messages[0]) ? t->input_messages : "[]",
                            (t->output_content && t->output_content[0]) ? t->output_content : "",
                            (t->system_prompt && t->system_prompt[0]) ? t->system_prompt : "",
                            pt,
                            ct,
                            tt,
                            lat,
                            ftt,
                            tps,
                            cost,
                            temp,
                            mtt,
                            tp,
                            t->status[0] ? t->status : "ok",
                            err_msg,
                            (meta_final && meta_final[0]) ? meta_final : "{}",
                            NULL};

    CSILK_LOG_I("mf_ai_trace_save: user_id=%lld model='%s' provider='%s' status='%s' tokens=%d",
                (long long)t->user_id,
                t->model,
                t->provider,
                t->status,
                t->total_tokens);
    csilk_json_t* r = csilk_db_query_param_json(pool, sql, params);
    int64_t       id = 0;
    if (r && csilk_json_array_size(r) > 0) {
        id = db_get_int(csilk_json_array_get(r, 0), "id");
    }
    if (id > 0) {
        t->id = id;
    }
    CSILK_LOG_I("mf_ai_trace_save: id=%lld", (long long)id);
    csilk_json_free(r);

    /* Trace retention policy (env PICO_AGENT_TRACE_RETENTION_ROWS, 0/unset = no cleanup):
     * Trim by row count after insertion, keeping only the newest N rows for that user to prevent unbounded ai_traces growth
     * (input_messages/output_content rows are wide). Trimming after insertion avoids the 'trim before insert'
     * off-by-one that would keep the table at N+1 rows. */
    {
        static _Atomic int retention_rows = -1;
        int                limit = atomic_load_explicit(&retention_rows, memory_order_acquire);
        if (limit < 0) {
            const char* env_rows = getenv("PICO_AGENT_TRACE_RETENTION_ROWS");
            limit = (env_rows && env_rows[0]) ? atoi(env_rows) : 0;
            if (limit < 1) {
                limit = 0;
            }
            atomic_store_explicit(&retention_rows, limit, memory_order_release);
        }
        if (limit > 0) {
            char limit_s[32];
            snprintf(limit_s, sizeof(limit_s), "%d", limit);
            csilk_json_t* pr = csilk_db_query_param_json(
                pool,
                "DELETE FROM ai_traces WHERE user_id=? AND id NOT IN "
                "(SELECT id FROM ai_traces WHERE user_id=? ORDER BY created_at DESC, id DESC "
                "LIMIT ?) RETURNING id",
                (const char*[]){uid, uid, limit_s, NULL});
            int purged = pr ? (int)csilk_json_array_size(pr) : -1;
            if (purged > 0) {
                CSILK_LOG_I(
                    "trace retention purged=%d rows (limit=%d, user=%s)", purged, limit, uid);
            }
            if (pr) {
                csilk_json_free(pr);
            }
        }
    }

    free(meta_final);
    return id;
}

int
mf_ai_trace_repo_delete_by_session(csilk_db_pool_t* pool, int64_t user_id, int64_t session_id)
{
    if (!pool || user_id <= 0 || session_id <= 0) {
        return 0;
    }
    int rc = csilk_db_exec_param_typed(pool,
                                       "DELETE FROM ai_traces WHERE session_id=? AND user_id=?",
                                       (const csilk_db_param_t[]){db_param_i64(session_id),
                                                                  db_param_i64(user_id),
                                                                  csilk_db_params_end()});
    return (rc == 0) ? 0 : -1;
}

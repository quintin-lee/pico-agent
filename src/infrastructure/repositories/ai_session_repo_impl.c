#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "common/db.h"
#include "common/sql_builder.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
sid_str(int64_t sid, char out[static 32])
{
    snprintf(out, 32, "%lld", (long long)sid);
}

static void
uid_str(int64_t uid, char out[static 32])
{
    snprintf(out, 32, "%lld", (long long)uid);
}

csilk_json_t*
mf_ai_session_list(
    csilk_db_pool_t* pool, int64_t user_id, int64_t page, int64_t page_size, int64_t* total)
{
    if (page < 1) {
        page = 1;
    }
    if (page_size < 1 || page_size > 500) {
        page_size = (page_size < 1) ? 20 : 500;
    }
    char uid[32];
    uid_str(user_id, uid);
    csilk_json_t* cnt =
        csilk_db_query_param_json(pool,
                                  "SELECT COUNT(*) as cnt FROM ai_sessions WHERE user_id=?",
                                  (const char*[]){uid, NULL});
    if (total) {
        *total = 0;
        if (cnt && csilk_json_array_size(cnt) > 0) {
            *total = db_get_int(csilk_json_array_get(cnt, 0), "cnt");
        }
    }
    if (cnt) {
        csilk_json_free(cnt);
    }

    return csilk_db_query_param_json_typed(
        pool,
        "SELECT id, user_id, title, model, provider, "
        "created_at, updated_at "
        "FROM ai_sessions WHERE user_id=? ORDER BY updated_at DESC LIMIT ? OFFSET ?",
        (const csilk_db_param_t[]){db_param_text(uid),
                                   db_param_i64(page_size),
                                   db_param_i64(((page - 1) * page_size)),
                                   csilk_db_params_end()});
}

csilk_json_t*
mf_ai_session_list_since(csilk_db_pool_t* pool, int64_t user_id, int64_t since_ts, int limit)
{
    if (limit < 1 || limit > 500) {
        limit = 100;
    }
    const char* sql = db_is_postgres()
        ? "SELECT id, user_id, title, model, provider, created_at, updated_at "
          "FROM ai_sessions "
          "WHERE user_id=? AND updated_at >= to_timestamp(?) "
          "ORDER BY updated_at ASC, id ASC LIMIT ?"
        : "SELECT id, user_id, title, model, provider, created_at, updated_at "
          "FROM ai_sessions "
          "WHERE user_id=? AND updated_at >= datetime(?, 'unixepoch') "
          "ORDER BY updated_at ASC, id ASC LIMIT ?";
    return csilk_db_query_param_json_typed(
        pool,
        sql,
        (const csilk_db_param_t[]){db_param_i64(user_id),
                                   db_param_i64(since_ts),
                                   db_param_i64(limit),
                                   csilk_db_params_end()});
}

csilk_json_t*
mf_ai_session_get(csilk_db_pool_t* pool, int64_t user_id, int64_t id)
{
    char uid[32], id_s[32];
    uid_str(user_id, uid);
    sid_str(id, id_s);
    csilk_json_t* r = csilk_db_query_param_json(pool,
                                                "SELECT id, user_id, title, model, provider, "
                                                "created_at, updated_at "
                                                "FROM ai_sessions WHERE id=? AND user_id=?",
                                                (const char*[]){id_s, uid, NULL});
    if (!r || csilk_json_array_size(r) == 0) {
        csilk_json_free(r);
        return NULL;
    }
    return r;
}

int64_t
mf_ai_session_find_by_title(csilk_db_pool_t* pool, int64_t user_id, const char* title)
{
    char uid[32];
    uid_str(user_id, uid);
    if (!title) {
        return 0;
    }
    csilk_json_t* r = csilk_db_query_param_json(
        pool,
        "SELECT id FROM ai_sessions WHERE user_id=? AND title=? ORDER BY id DESC LIMIT 1",
        (const char*[]){uid, title, NULL});
    if (!r || csilk_json_array_size(r) == 0) {
        csilk_json_free(r);
        return 0;
    }
    int64_t id = db_get_int(csilk_json_array_get(r, 0), "id");
    csilk_json_free(r);
    return id;
}

int64_t
mf_ai_session_insert(csilk_db_pool_t* pool,
                     int64_t          user_id,
                     const char*      title,
                     const char*      model,
                     const char*      provider)
{
    char uid[32], m[128], p[64];
    uid_str(user_id, uid);
    strncpy(m, model ? model : "deepseek-chat", sizeof(m) - 1);
    m[sizeof(m) - 1] = '\0';
    strncpy(p, provider ? provider : "deepseek", sizeof(p) - 1);
    p[sizeof(p) - 1] = '\0';
    csilk_json_t* r =
        csilk_db_query_param_json(pool,
                                  "INSERT INTO ai_sessions (user_id, title, model, provider) "
                                  "VALUES (?, ?, ?, ?) RETURNING id",
                                  (const char*[]){uid, title ? title : "New chat", m, p, NULL});
    int64_t id = 0;
    if (r && csilk_json_array_size(r) > 0) {
        id = db_get_int(csilk_json_array_get(r, 0), "id");
    }
    csilk_json_free(r);
    return id;
}

int
mf_ai_session_update(csilk_db_pool_t* pool,
                     int64_t          user_id,
                     int64_t          id,
                     const char*      title,
                     const char*      model,
                     const char*      provider)
{
    if ((!title || !title[0]) && (!model || !model[0]) && (!provider || !provider[0])) {
        return 1;
    }

    char             sql[1024];
    mf_sql_builder_t qb;
    mf_sql_init(&qb, sql, sizeof(sql));
    bool has_set = false;
    mf_sql_append(&qb, "UPDATE ai_sessions SET ");
    mf_sql_set_raw(&qb, &has_set, "updated_at=CURRENT_TIMESTAMP");
    if (title && title[0]) {
        mf_sql_set_str(&qb, &has_set, "title", title);
    }
    if (model && model[0]) {
        mf_sql_set_str(&qb, &has_set, "model", model);
    }
    if (provider && provider[0]) {
        mf_sql_set_str(&qb, &has_set, "provider", provider);
    }
    mf_sql_append(&qb, " WHERE id=? AND user_id=? RETURNING id");
    mf_sql_bind_i64(&qb, id);
    mf_sql_bind_i64(&qb, user_id);
    if (!mf_sql_ok(&qb)) {
        return 0;
    }

    csilk_json_t* r = csilk_db_query_param_json(pool, mf_sql_str(&qb), mf_sql_params(&qb));
    int           affected = r ? (int)csilk_json_array_size(r) : 0;
    csilk_json_free(r);
    return affected > 0;
}

int
mf_ai_session_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id)
{
    char uid[32], id_s[32];
    uid_str(user_id, uid);
    sid_str(id, id_s);
    csilk_json_t* r =
        csilk_db_query_param_json(pool,
                                  "DELETE FROM ai_sessions WHERE id=? AND user_id=? RETURNING id",
                                  (const char*[]){id_s, uid, NULL});
    int affected = r ? (int)csilk_json_array_size(r) : 0;
    csilk_json_free(r);
    return affected > 0;
}

int
mf_ai_message_delete_last_assistant(csilk_db_pool_t* pool, int64_t session_id)
{
    char sid[32];
    sid_str(session_id, sid);
    /* Only delete assistant rows 'after the last user message': if the previous turn failed (only the
       user row was persisted, no assistant row), the old implementation wrongly deleted the correct reply
       from an earlier turn, corrupting context */
    csilk_json_t* r = csilk_db_query_param_json(
        pool,
        "DELETE FROM ai_messages WHERE session_id=? AND role='assistant' AND id > COALESCE("
        "  (SELECT MAX(id) FROM ai_messages WHERE session_id=? AND role='user'), 0"
        ") RETURNING id",
        (const char*[]){sid, sid, NULL});
    int affected = r ? (int)csilk_json_array_size(r) : 0;
    if (r) {
        csilk_json_free(r);
    }
    return affected;
}

int
mf_ai_messages_delete_from(csilk_db_pool_t* pool, int64_t session_id, int64_t from_id)
{
    if (!pool || session_id <= 0 || from_id <= 0) {
        return -1;
    }
    char sid[32];
    sid_str(session_id, sid);
    csilk_json_t* r = csilk_db_query_param_json_typed(
        pool,
        "DELETE FROM ai_messages WHERE session_id=? AND id>=? RETURNING id",
        (const csilk_db_param_t[]){
            db_param_text(sid), db_param_i64(from_id), csilk_db_params_end()});
    int affected = r ? (int)csilk_json_array_size(r) : 0;
    if (r) {
        csilk_json_free(r);
    }
    return affected;
}

csilk_json_t*
mf_ai_message_list(
    csilk_db_pool_t* pool, int64_t session_id, int64_t page, int64_t page_size, int64_t* total)
{
    if (page < 1) {
        page = 1;
    }
    if (page_size < 1 || page_size > 500) {
        page_size = (page_size < 1) ? 20 : 500;
    }
    char sid[32];
    sid_str(session_id, sid);
    csilk_json_t* cnt =
        csilk_db_query_param_json(pool,
                                  "SELECT COUNT(*) as cnt FROM ai_messages WHERE session_id=?",
                                  (const char*[]){sid, NULL});
    if (total) {
        *total = 0;
        if (cnt && csilk_json_array_size(cnt) > 0) {
            *total = db_get_int(csilk_json_array_get(cnt, 0), "cnt");
        }
    }
    if (cnt) {
        csilk_json_free(cnt);
    }

    return csilk_db_query_param_json_typed(
        pool,
        "SELECT id, session_id, role, content, thinking_content, tool_calls, memory_refs, model, "
        "created_at "
        "FROM ("
        "  SELECT id, session_id, role, content, thinking_content, tool_calls, memory_refs, model, "
        "created_at "
        "  FROM ai_messages WHERE session_id=? ORDER BY id DESC LIMIT ? OFFSET ?"
        ") t ORDER BY id ASC",
        (const csilk_db_param_t[]){db_param_text(sid),
                                   db_param_i64(page_size),
                                   db_param_i64(((page - 1) * page_size)),
                                   csilk_db_params_end()});
}

csilk_json_t*
mf_ai_message_recent(csilk_db_pool_t* pool, int64_t session_id, int limit)
{
    char sid[32];
    sid_str(session_id, sid);
    return csilk_db_query_param_json_typed(
        pool,
        "SELECT role, content FROM ("
        "  SELECT role, content, created_at, id "
        "  FROM ai_messages WHERE session_id=? "
        "  ORDER BY created_at DESC, id DESC "
        "  LIMIT ?"
        ") t ORDER BY created_at ASC, id ASC",
        (const csilk_db_param_t[]){db_param_text(sid), db_param_i64(limit), csilk_db_params_end()});
}

csilk_json_t*
mf_ai_message_list_after(csilk_db_pool_t* pool, int64_t session_id, int64_t after_id, int limit)
{
    char sid[32];
    sid_str(session_id, sid);
    if (limit < 1 || limit > 500) {
        limit = 100;
    }
    return csilk_db_query_param_json_typed(
        pool,
        "SELECT id, session_id, role, content, thinking_content, tool_calls, memory_refs, model, "
        "created_at "
        "FROM ai_messages WHERE session_id=? AND id > ? ORDER BY id ASC LIMIT ?",
        (const csilk_db_param_t[]){db_param_text(sid),
                                   db_param_i64(after_id),
                                   db_param_i64(limit),
                                   csilk_db_params_end()});
}

int64_t
mf_ai_message_insert_ex(csilk_db_pool_t* pool,
                        int64_t          session_id,
                        const char*      role,
                        const char*      content,
                        const char*      model,
                        const char*      thinking_content,
                        const char*      tool_calls_json,
                        const char*      memory_refs_json)
{
    char sid[32], m[128];
    sid_str(session_id, sid);
    strncpy(m, model ? model : "", sizeof(m) - 1);
    m[sizeof(m) - 1] = '\0';
    const char*   tc = thinking_content ? thinking_content : "";
    const char*   tj = tool_calls_json ? tool_calls_json : "";
    const char*   mr = memory_refs_json ? memory_refs_json : "";
    csilk_json_t* r = csilk_db_query_param_json(
        pool,
        "INSERT INTO ai_messages (session_id, role, "
        "content, model, thinking_content, tool_calls, memory_refs) VALUES (?, ?, ?, ?, ?, ?, ?) "
        "RETURNING id",
        (const char*[]){sid, role, content, m, tc, tj, mr, NULL});
    int64_t id = 0;
    if (r && csilk_json_array_size(r) > 0) {
        id = db_get_int(csilk_json_array_get(r, 0), "id");
    }
    csilk_json_free(r);

    /* Keep session.updated_at fresh so incremental sync sees new messages. */
    if (id > 0) {
        csilk_json_t* touch = csilk_db_query_param_json_typed(
            pool,
            "UPDATE ai_sessions SET updated_at = CURRENT_TIMESTAMP WHERE id = ?",
            (const csilk_db_param_t[]){db_param_text(sid), csilk_db_params_end()});
        if (touch) {
            csilk_json_free(touch);
        }
    }
    return id;
}

int64_t
mf_ai_message_insert(csilk_db_pool_t* pool,
                     int64_t          session_id,
                     const char*      role,
                     const char*      content,
                     const char*      model,
                     const char*      thinking_content,
                     const char*      tool_calls_json)
{
    return mf_ai_message_insert_ex(
        pool, session_id, role, content, model, thinking_content, tool_calls_json, NULL);
}

char*
mf_ai_summary_get(csilk_db_pool_t* pool, int64_t session_id)
{
    char sid[32];
    sid_str(session_id, sid);
    csilk_json_t* r = csilk_db_query_param_json(
        pool,
        "SELECT summary_text FROM ai_session_summaries WHERE session_id=?",
        (const char*[]){sid, NULL});
    char* result = NULL;
    if (r && csilk_json_array_size(r) > 0) {
        const char* text = csilk_json_get_string(csilk_json_array_get(r, 0), "summary_text");
        if (text && text[0]) {
            result = strdup(text);
        }
    }
    csilk_json_free(r);
    return result;
}

int
mf_ai_summary_upsert(csilk_db_pool_t* pool,
                     int64_t          session_id,
                     int64_t          user_id,
                     const char*      summary_text,
                     int              token_count)
{
    char sid[32], uid[32];
    sid_str(session_id, sid);
    uid_str(user_id, uid);
    csilk_json_t* r = csilk_db_query_param_json_typed(
        pool,
        "INSERT INTO ai_session_summaries (session_id, user_id, summary_text, token_count) "
        "VALUES (?, ?, ?, ?) "
        "ON CONFLICT (session_id) DO UPDATE SET "
        "summary_text = EXCLUDED.summary_text, "
        "token_count = EXCLUDED.token_count, "
        "updated_at = CURRENT_TIMESTAMP RETURNING id",
        (const csilk_db_param_t[]){db_param_text(sid),
                                   db_param_text(uid),
                                   db_param_text(summary_text ? summary_text : ""),
                                   db_param_i64(token_count),
                                   csilk_db_params_end()});
    int affected = r ? (int)csilk_json_array_size(r) : 0;
    csilk_json_free(r);
    return affected > 0;
}

csilk_json_t*
mf_ai_summary_list_recent(csilk_db_pool_t* pool,
                          int64_t          user_id,
                          int64_t          exclude_session_id,
                          int              limit)
{
    if (!pool || user_id <= 0) {
        return NULL;
    }
    if (limit <= 0 || limit > 100) {
        limit = 60;
    }
    char uid[32], ex_sid[32];
    uid_str(user_id, uid);
    sid_str(exclude_session_id > 0 ? exclude_session_id : 0, ex_sid);
    return csilk_db_query_param_json_typed(
        pool,
        "SELECT s.session_id, COALESCE(sess.title, '') AS title, s.summary_text, s.updated_at "
        "FROM ai_session_summaries s "
        "JOIN ai_sessions sess ON sess.id = s.session_id "
        "WHERE s.user_id = ? AND sess.user_id = ? AND s.session_id != ? "
        "ORDER BY s.updated_at DESC, s.id DESC LIMIT ?",
        (const csilk_db_param_t[]){db_param_text(uid),
                                   db_param_text(uid),
                                   db_param_text(ex_sid),
                                   db_param_i64(limit),
                                   csilk_db_params_end()});
}

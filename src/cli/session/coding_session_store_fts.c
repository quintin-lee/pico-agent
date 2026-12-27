/**
 * @file coding_session_store_fts.c
 * @brief FTS5 trigram full-text index over CLI session message content.
 *
 * The index (`cli_session_fts`, see sql/cli_sessions/V004__session_fts.sql)
 * mirrors each message's searchable `content` text so the `recall` tool can
 * substring-search past sessions. It is repopulated on every session save and
 * cleared on session delete, and lazily backfilled when empty. All functions
 * here run on a pool supplied by the caller (which holds the store lock); the
 * public `pico_cli_session_search` acquires that lock itself.
 */

#include "cli/session/coding_session_store_internal.h"

#include "common/db.h"
#include "common/db_params.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PICO_CLI_FTS_MAX_QUERY 200
#define PICO_CLI_FTS_BODY_CAP 400
#define PICO_CLI_FTS_DEFAULT_LIMIT 8
#define PICO_CLI_FTS_MAX_LIMIT 50

/* Searchable text of one message object: its "content" string ("" when none). */
static const char*
pico_cli_fts_text(const csilk_json_t* msg)
{
    if (!msg || !csilk_json_is_object(msg)) {
        return "";
    }
    const char* c = csilk_json_get_string(msg, "content");
    return c ? c : "";
}

int
pico_cli_fts_replace_session(csilk_db_pool_t*   pool,
                             const char*        session_id,
                             const csilk_json_t* history)
{
    if (!pool || !session_id || !session_id[0]) {
        return -1;
    }
    csilk_db_param_t del[] = {db_param_text(session_id), csilk_db_params_end()};
    if (csilk_db_exec_param_typed(
            pool, "DELETE FROM cli_session_fts WHERE session_id = ?", del) != 0) {
        return -1;
    }
    if (!history || !csilk_json_is_array(history)) {
        return 0;
    }
    size_t n = csilk_json_array_size(history);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* item = csilk_json_array_get(history, i);
        const char*         text = pico_cli_fts_text(item);
        if (!text || !text[0]) {
            continue;
        }
        csilk_db_param_t ins[] = {
            db_param_text(session_id),
            db_param_i64((int64_t)i),
            db_param_text(text),
            csilk_db_params_end(),
        };
        if (csilk_db_exec_param_typed(
                pool,
                "INSERT INTO cli_session_fts (session_id, seq, body) VALUES (?, ?, ?)",
                ins) != 0) {
            return -1;
        }
    }
    return 0;
}

int
pico_cli_fts_delete_session(csilk_db_pool_t* pool, const char* session_id)
{
    if (!pool || !session_id || !session_id[0]) {
        return -1;
    }
    csilk_db_param_t del[] = {db_param_text(session_id), csilk_db_params_end()};
    return csilk_db_exec_param_typed(
        pool, "DELETE FROM cli_session_fts WHERE session_id = ?", del);
}

/* Build a safe FTS5 phrase query: wrap in double quotes, doubling inner
 * quotes and neutralizing newlines so the trigram matcher treats it as one
 * substring phrase. Returns a malloc'd string or NULL. */
static char*
pico_cli_fts_phrase(const char* query)
{
    if (!query || !query[0]) {
        return NULL;
    }
    size_t ql = strlen(query);
    if (ql > PICO_CLI_FTS_MAX_QUERY) {
        ql = PICO_CLI_FTS_MAX_QUERY;
    }
    /* Worst case: every char doubled + surrounding quotes + NUL. */
    char* out = (char*)malloc(ql * 2 + 3);
    if (!out) {
        return NULL;
    }
    size_t o = 0;
    out[o++] = '"';
    for (size_t i = 0; i < ql; i++) {
        char c = query[i];
        if (c == '"') {
            out[o++] = '"';
            out[o++] = '"';
        } else if (c == '\n' || c == '\r' || c == '\t') {
            out[o++] = ' ';
        } else {
            out[o++] = c;
        }
    }
    out[o++] = '"';
    out[o] = '\0';
    return out;
}

csilk_json_t*
pico_cli_fts_search(csilk_db_pool_t* pool, const char* query, int limit)
{
    if (!pool || !query || !query[0]) {
        return NULL;
    }
    if (limit <= 0) {
        limit = PICO_CLI_FTS_DEFAULT_LIMIT;
    }
    if (limit > PICO_CLI_FTS_MAX_LIMIT) {
        limit = PICO_CLI_FTS_MAX_LIMIT;
    }
    char* phrase = pico_cli_fts_phrase(query);
    if (!phrase) {
        return NULL;
    }
    csilk_db_param_t p[] = {
        db_param_text(phrase),
        db_param_i64((int64_t)limit),
        csilk_db_params_end(),
    };
    char sql[256];
    snprintf(sql,
             sizeof(sql),
             "SELECT session_id, seq, substr(body, 1, %d) AS body "
             "FROM cli_session_fts WHERE cli_session_fts MATCH ? "
             "ORDER BY rank LIMIT ?",
             PICO_CLI_FTS_BODY_CAP);
    csilk_json_t* rows = csilk_db_query_param_json_typed(pool, sql, p);
    free(phrase);
    return rows;
}

/* Rebuild the entire FTS index from cli_session_messages (lazy backfill for
 * sessions saved before the index existed, or after an external DB reset). */
int
pico_cli_fts_reindex_all(csilk_db_pool_t* pool)
{
    if (!pool) {
        return -1;
    }
    csilk_db_param_t none[] = {csilk_db_params_end()};
    csilk_db_exec_param_typed(pool, "DELETE FROM cli_session_fts", none);
    csilk_json_t* rows = csilk_db_query_param_json_typed(
        pool,
        "SELECT session_id, seq, payload_json FROM cli_session_messages "
        "ORDER BY session_id, seq",
        none);
    if (!rows) {
        return -1;
    }
    size_t n = csilk_json_array_size(rows);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* row = csilk_json_array_get(rows, i);
        if (!row) {
            continue;
        }
        const char* sid     = csilk_json_get_string(row, "session_id");
        const char* payload = csilk_json_get_string(row, "payload_json");
        int64_t     seq     = csilk_json_get_int(row, "seq");
        if (!sid || !sid[0] || !payload) {
            continue;
        }
        csilk_json_t* msg  = csilk_json_parse(payload);
        const char*   text = pico_cli_fts_text(msg);
        if (text && text[0]) {
            csilk_db_param_t ins[] = {
                db_param_text(sid),
                db_param_i64(seq),
                db_param_text(text),
                csilk_db_params_end(),
            };
            csilk_db_exec_param_typed(
                pool,
                "INSERT INTO cli_session_fts (session_id, seq, body) VALUES (?, ?, ?)",
                ins);
        }
        csilk_json_free(msg);
    }
    csilk_json_free(rows);
    return 0;
}

/* True when the FTS index has no rows at all. */
static bool
pico_cli_fts_is_empty(csilk_db_pool_t* pool)
{
    csilk_db_param_t  none[] = {csilk_db_params_end()};
    csilk_json_t*     rows   = csilk_db_query_param_json_typed(
        pool, "SELECT COUNT(*) AS c FROM cli_session_fts", none);
    if (!rows) {
        return true;
    }
    bool empty = (csilk_json_array_size(rows) == 0) ||
                 (csilk_json_get_int(csilk_json_array_get(rows, 0), "c") == 0);
    csilk_json_free(rows);
    return empty;
}

/* Public entry: search past CLI sessions. Acquires the store lock, lazily
 * backfills the index when empty but messages exist, runs the trigram MATCH,
 * and returns a JSON array of {session_id, seq, body} rows (caller frees) or
 * NULL when unavailable / no match. */
csilk_json_t*
pico_cli_session_search(const char* query, int limit)
{
    if (!query || !query[0]) {
        return NULL;
    }
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return NULL;
    }
    if (pico_cli_fts_is_empty(pool)) {
        csilk_db_param_t  none[] = {csilk_db_params_end()};
        csilk_json_t*     rows   = csilk_db_query_param_json_typed(
            pool, "SELECT COUNT(*) AS c FROM cli_session_messages", none);
        bool has_msgs = rows && csilk_json_get_int(csilk_json_array_get(rows, 0), "c") > 0;
        csilk_json_free(rows);
        if (has_msgs) {
            pico_cli_fts_reindex_all(pool);
        }
    }
    csilk_json_t* results = pico_cli_fts_search(pool, query, limit);
    pico_cli_store_unlock();
    return results;
}

/**
 * @file coding_session_store_crud.c
 * @brief Save / load / list / resolve for the dedicated CLI session store.
 *
 * All operations run on the private pool under the store lock; multi-statement
 * writes use BEGIN IMMEDIATE so a single-connection pool stays transactional.
 */

#include "cli/session/coding_session_store_internal.h"

#include "cli/session/coding_session_priv.h"
#include "common/db.h"
#include "common/db_params.h"
#include "services/ai/coding/context/coding_types.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* Internal insert helper (shared with the legacy JSON importer)     */
/* ------------------------------------------------------------------ */

int
pico_cli_store_insert_session_locked(csilk_db_pool_t*              pool,
                                     const pico_cli_session_meta_t* meta,
                                     const csilk_json_t*           history,
                                     int64_t                       created_at,
                                     int64_t                       updated_at,
                                     int64_t                       updated_at_ms,
                                     int64_t                       saved_seq)
{
    if (!pool || !meta || !meta->id[0]) {
        return -1;
    }
    static const char* sql =
        "INSERT INTO cli_sessions (id, workspace_root, title, provider, model, reasoning_effort, "
        "git_branch, git_commit, forked_from, worktree_base_repo, worktree_name, sandbox, approval, "
        "created_at, updated_at, updated_at_ms, saved_seq, message_count, total_tokens, prompt_tokens, "
        "completion_tokens, cached_tokens, reasoning_tokens, compact_count, last_prompt_tokens, "
        "total_cost, last_response_id) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET workspace_root = excluded.workspace_root, "
        "title = excluded.title, provider = excluded.provider, model = excluded.model, "
        "reasoning_effort = excluded.reasoning_effort, git_branch = excluded.git_branch, "
        "git_commit = excluded.git_commit, forked_from = excluded.forked_from, "
        "worktree_base_repo = excluded.worktree_base_repo, worktree_name = excluded.worktree_name, "
        "sandbox = excluded.sandbox, approval = excluded.approval, "
        "created_at = CASE WHEN cli_sessions.created_at > 0 THEN cli_sessions.created_at "
        "ELSE excluded.created_at END, "
        "updated_at = excluded.updated_at, updated_at_ms = excluded.updated_at_ms, "
        "saved_seq = excluded.saved_seq, message_count = excluded.message_count, "
        "total_tokens = excluded.total_tokens, prompt_tokens = excluded.prompt_tokens, "
        "completion_tokens = excluded.completion_tokens, cached_tokens = excluded.cached_tokens, "
        "reasoning_tokens = excluded.reasoning_tokens, compact_count = excluded.compact_count, "
        "last_prompt_tokens = excluded.last_prompt_tokens, total_cost = excluded.total_cost, "
        "last_response_id = excluded.last_response_id";
    csilk_db_param_t params[] = {
        db_param_text(meta->id),
        db_param_text(meta->workspace_root),
        db_param_text(meta->title),
        db_param_text(meta->provider),
        db_param_text(meta->model),
        db_param_text(meta->reasoning_effort),
        db_param_text(meta->git_branch),
        db_param_text(meta->git_commit),
        db_param_text(meta->forked_from),
        db_param_text(meta->worktree_base_repo),
        db_param_text(meta->worktree_name),
        db_param_text(ai_sandbox_mode_to_string(meta->sandbox)),
        db_param_text(ai_approval_policy_to_string(meta->approval)),
        db_param_i64(created_at),
        db_param_i64(updated_at),
        db_param_i64(updated_at_ms),
        db_param_i64(saved_seq),
        db_param_i64((int64_t)meta->message_count),
        db_param_i64((int64_t)meta->total_tokens),
        db_param_i64((int64_t)meta->prompt_tokens),
        db_param_i64((int64_t)meta->completion_tokens),
        db_param_i64((int64_t)meta->cached_tokens),
        db_param_i64((int64_t)meta->reasoning_tokens),
        db_param_i64((int64_t)meta->compact_count),
        db_param_i64((int64_t)meta->last_prompt_tokens),
        db_param_f64(meta->total_cost),
        db_param_text(meta->last_response_id),
        csilk_db_params_end(),
    };
    if (csilk_db_exec_param_typed(pool, sql, params) != 0) {
        return -1;
    }

    /* Replace message rows (caller owns the transaction so partial writes roll back). */
    csilk_db_param_t del_params[] = {db_param_text(meta->id), csilk_db_params_end()};
    if (csilk_db_exec_param_typed(pool, "DELETE FROM cli_session_messages WHERE session_id = ?",
                                  del_params) != 0) {
        return -1;
    }
    if (!history || !csilk_json_is_array(history)) {
        pico_cli_fts_delete_session(pool, meta->id);
        return 0;
    }
    size_t n = csilk_json_array_size(history);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* item = csilk_json_array_get(history, i);
        if (!item) {
            continue;
        }
        size_t      json_len = 0;
        char*       payload = csilk_json_serialize(item, &json_len);
        if (!payload) {
            return -1;
        }
        csilk_db_param_t msg_params[] = {
            db_param_text(meta->id),
            db_param_i64((int64_t)i),
            db_param_text(payload),
            csilk_db_params_end(),
        };
        int rc = csilk_db_exec_param_typed(
            pool,
            "INSERT INTO cli_session_messages (session_id, seq, payload_json) VALUES (?, ?, ?)",
            msg_params);
        free(payload);
        if (rc != 0) {
            return -1;
        }
    }
    pico_cli_fts_replace_session(pool, meta->id, history);
    return 0;
}

void
pico_cli_store_emit_saved_event(const pico_cli_session_meta_t* meta)
{
    if (!meta || !meta->id[0]) {
        return;
    }
    csilk_json_t* ev = csilk_json_object();
    if (!ev) {
        return;
    }
    csilk_json_add_string(ev, "id", meta->id);
    csilk_json_add_string(ev, "title", meta->title);
    csilk_json_add_number(ev, "message_count", (double)meta->message_count);
    csilk_json_add_number(ev, "total_tokens", (double)meta->total_tokens);
    csilk_json_add_number(ev, "total_cost", meta->total_cost);
    (void)pico_cli_rollout_append(meta->id, "session_saved", ev);
    csilk_json_free(ev);
}

/* ------------------------------------------------------------------ */
/* Public API                                                         */
/* ------------------------------------------------------------------ */

int
pico_cli_store_save(const pico_cli_session_meta_t* meta_in, const csilk_json_t* history)
{
    if (!meta_in || !meta_in->id[0] || !pico_cs_is_safe_session_id(meta_in->id)) {
        return -1;
    }
    if (history && !csilk_json_is_array(history)) {
        return -1;
    }
    /* Copy meta so derived title/git fields do not mutate the caller's struct. */
    pico_cli_session_meta_t meta = *meta_in;
    if (!meta.title[0]) {
        pico_cs_derive_session_title(history, meta.title, sizeof(meta.title));
    }
    if (!meta.git_branch[0] && meta.workspace_root[0]) {
        pico_cli_git_summary(
            meta.workspace_root, meta.git_branch, sizeof(meta.git_branch), NULL);
    }
    if (!meta.git_commit[0] && meta.workspace_root[0]) {
        pico_cli_git_head_short(meta.workspace_root, meta.git_commit, sizeof(meta.git_commit));
    }

    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return -1;
    }
    struct timespec now_ts = {0};
    (void)clock_gettime(CLOCK_REALTIME, &now_ts);
    int64_t now_sec = (int64_t)now_ts.tv_sec;
    int64_t now_ms = now_sec * 1000LL + (int64_t)(now_ts.tv_nsec / 1000000L);
    int64_t ts = meta.updated_at > 0 ? meta.updated_at : now_sec;
    int64_t ts_ms = meta.updated_at_ms;
    if (ts_ms <= 0) {
        if (ts == now_sec) {
            ts_ms = now_ms;
        } else if (ts == now_sec - 1) {
            ts_ms = ts * 1000LL + 999LL;
        } else {
            ts_ms = ts * 1000LL;
        }
    }
    int64_t cts = meta.created_at > 0 ? meta.created_at : ts;
    meta.message_count =
        (history && csilk_json_is_array(history)) ? (int)csilk_json_array_size(history) : 0;

    int rc = -1;
    if (pico_cli_store_tx_begin(pool) != 0) {
        goto done;
    }
    /* saved_seq inside the transaction: monotonically increasing save counter. */
    int64_t saved_seq = 0;
    csilk_db_param_t seq_params[] = {db_param_text(meta.id), csilk_db_params_end()};
    csilk_json_t*    seq_rows = csilk_db_query_param_json_typed(
        pool, "SELECT saved_seq FROM cli_sessions WHERE id = ?", seq_params);
    if (!seq_rows) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    if (csilk_json_array_size(seq_rows) > 0) {
        saved_seq = db_get_int(csilk_json_array_get(seq_rows, 0), "saved_seq") + 1;
    }
    csilk_json_free(seq_rows);
    if (pico_cli_store_insert_session_locked(pool, &meta, history, cts, ts, ts_ms, saved_seq) != 0) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    if (pico_cli_store_tx_commit(pool) != 0) {
        goto done;
    }
    rc = 0;
done:
    pico_cli_store_unlock();
    if (rc == 0) {
        pico_cli_store_emit_saved_event(&meta);
    }
    return rc;
}

static csilk_json_t*
load_history_locked(csilk_db_pool_t* pool, const char* id)
{
    csilk_json_t* out = csilk_json_array();
    if (!out) {
        return NULL;
    }
    csilk_db_param_t params[] = {db_param_text(id), csilk_db_params_end()};
    csilk_json_t*    rows = csilk_db_query_param_json_typed(
        pool,
        "SELECT payload_json FROM cli_session_messages WHERE session_id = ? ORDER BY seq ASC",
        params);
    if (!rows) {
        csilk_json_free(out);
        return NULL;
    }
    size_t n = csilk_json_array_size(rows);
    for (size_t i = 0; i < n; i++) {
        const char* payload =
            csilk_json_get_string(csilk_json_array_get(rows, i), "payload_json");
        if (!payload) {
            continue;
        }
        csilk_json_t* item = csilk_json_parse(payload);
        if (item) {
            csilk_json_array_append(out, item);
        }
    }
    csilk_json_free(rows);
    return out;
}

int
pico_cli_store_load(const char*              id,
                    pico_cli_session_meta_t* out_meta,
                    csilk_json_t**           out_history)
{
    if (!id || !id[0] || !pico_cs_is_safe_session_id(id)) {
        return -1;
    }
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return -1;
    }
    int rc = -1;
    csilk_db_param_t params[] = {db_param_text(id), csilk_db_params_end()};
    csilk_json_t*    rows = csilk_db_query_param_json_typed(
        pool,
        "SELECT " CLI_STORE_META_COLUMNS " FROM cli_sessions WHERE id = ?",
        params);
    if (!rows || csilk_json_array_size(rows) == 0) {
        csilk_json_free(rows);
        goto done;
    }
    const csilk_json_t* row = csilk_json_array_get(rows, 0);
    if (out_meta) {
        pico_cs_parse_session_meta(row, out_meta);
    }
    if (out_history) {
        csilk_json_t* hist = load_history_locked(pool, id);
        if (!hist) {
            goto done;
        }
        *out_history = hist;
    }
    rc = 0;
done:
    csilk_json_free(rows);
    pico_cli_store_unlock();
    return rc;
}

int
pico_cli_store_list(const char*              workspace_root,
                    pico_cli_session_meta_t* out_items,
                    size_t                   max_items)
{
    if (!out_items || max_items == 0) {
        return 0;
    }
    const char* ws = workspace_root ? workspace_root : "";
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return -1;
    }
    csilk_db_param_t params[] = {
        db_param_text(ws), db_param_text(ws), db_param_i64((int64_t)max_items),
        csilk_db_params_end(),
    };
    /* Ordering mirrors the legacy JSON backend (updated_at, updated_at_ms, file
     * mtime, id): saved_seq breaks re-save ties within one session, and the
     * implicit rowid (insertion order) breaks cross-session ties, standing in
     * for the old file mtime. */
    csilk_json_t* rows = csilk_db_query_param_json_typed(
        pool,
        "SELECT " CLI_STORE_META_COLUMNS " FROM cli_sessions "
        "WHERE (? = '' OR workspace_root = ?) "
        "ORDER BY updated_at DESC, updated_at_ms DESC, saved_seq DESC, rowid DESC LIMIT ?",
        params);
    if (!rows) {
        pico_cli_store_unlock();
        return -1;
    }
    size_t n = csilk_json_array_size(rows);
    if (n > max_items) {
        n = max_items;
    }
    for (size_t i = 0; i < n; i++) {
        pico_cs_parse_session_meta(csilk_json_array_get(rows, i), &out_items[i]);
    }
    csilk_json_free(rows);
    pico_cli_store_unlock();
    return (int)n;
}

char*
pico_cli_store_resolve_id(const char* id_or_prefix)
{
    if (!id_or_prefix || !id_or_prefix[0] || !pico_cs_is_safe_session_id(id_or_prefix)) {
        return NULL;
    }
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return NULL;
    }
    char* result = NULL;
    csilk_db_param_t params[] = {db_param_text(id_or_prefix), csilk_db_params_end()};
    csilk_json_t*    exact = csilk_db_query_param_json_typed(
        pool, "SELECT id FROM cli_sessions WHERE id = ?", params);
    if (exact && csilk_json_array_size(exact) > 0) {
        const char* id = csilk_json_get_string(csilk_json_array_get(exact, 0), "id");
        if (id) {
            result = strdup(id);
        }
    }
    csilk_json_free(exact);
    if (!result) {
        /* Unique-prefix resolution; LIKE wildcards in the prefix would be a bug, but
         * pico_cs_is_safe_session_id already restricts id characters. */
        char like[128];
        if (snprintf(like, sizeof(like), "%s%%", id_or_prefix) < (int)sizeof(like)) {
            csilk_db_param_t pparams[] = {db_param_text(like), csilk_db_params_end()};
            csilk_json_t*    rows = csilk_db_query_param_json_typed(
                pool,
                "SELECT id FROM cli_sessions WHERE id LIKE ? ORDER BY id ASC LIMIT 2",
                pparams);
            if (rows && csilk_json_array_size(rows) == 1) {
                const char* id = csilk_json_get_string(csilk_json_array_get(rows, 0), "id");
                if (id) {
                    result = strdup(id);
                }
            }
            csilk_json_free(rows);
        }
    }
    pico_cli_store_unlock();
    return result;
}

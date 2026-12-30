/**
 * @file coding_session_store_admin.c
 * @brief Rename / delete for the dedicated CLI session store.
 *
 * Delete removes the session row (messages cascade), writes an import-ledger
 * tombstone so the legacy <id>.json backup is never re-imported, and cleans the
 * auxiliary files (<id>.ext.json, .ext.json.lock, .rollout.jsonl, .json.lock).
 * The legacy <id>.json itself is kept as a backup per the migration design.
 */

#include "cli/session/coding_session_store_internal.h"

#include "cli/session/coding_session_priv.h"
#include "common/db.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_task_ledger.h"
#include "common/db_params.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int
pico_cli_store_rename(const char* id, const char* new_title)
{
    if (!id || !id[0] || !pico_cs_is_safe_session_id(id) || !new_title || !new_title[0]) {
        return -1;
    }
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return -1;
    }
    int rc = -1;
    if (pico_cli_store_tx_begin(pool) != 0) {
        goto done;
    }
    csilk_db_param_t find_params[] = {db_param_text(id), csilk_db_params_end()};
    csilk_json_t*    rows = csilk_db_query_param_json_typed(
        pool, "SELECT " CLI_STORE_META_COLUMNS " FROM cli_sessions WHERE id = ?", find_params);
    if (!rows) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    if (csilk_json_array_size(rows) == 0) {
        csilk_json_free(rows);
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    pico_cli_session_meta_t meta;
    pico_cs_parse_session_meta(csilk_json_array_get(rows, 0), &meta);
    int64_t saved_seq = db_get_int(csilk_json_array_get(rows, 0), "saved_seq") + 1;
    csilk_json_free(rows);

    /* Mirror the legacy rename: bump updated_at/updated_at_ms and saved_seq so the
     * session moves to the top of the list ordering. */
    struct timespec now_ts = {0};
    (void)clock_gettime(CLOCK_REALTIME, &now_ts);
    int64_t now_sec = (int64_t)now_ts.tv_sec;
    int64_t now_ms = now_sec * 1000LL + (int64_t)(now_ts.tv_nsec / 1000000L);
    csilk_db_param_t upd[] = {
        db_param_text(new_title),
        db_param_i64(now_sec),
        db_param_i64(now_ms),
        db_param_i64(saved_seq),
        db_param_text(id),
        csilk_db_params_end(),
    };
    if (csilk_db_exec_param_typed(
            pool,
            "UPDATE cli_sessions SET title = ?, updated_at = ?, updated_at_ms = ?, "
            "saved_seq = ? WHERE id = ?",
            upd) != 0) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    if (pico_cli_store_tx_commit(pool) != 0) {
        goto done;
    }
    snprintf(meta.title, sizeof(meta.title), "%s", new_title);
    meta.updated_at = now_sec;
    meta.updated_at_ms = now_ms;
    rc = 0;
done:
    pico_cli_store_unlock();
    if (rc == 0) {
        pico_cli_store_emit_saved_event(&meta);
    }
    return rc;
}

static void
delete_aux_files(const char* id)
{
    char dir[PATH_MAX];
    if (!pico_cs_get_session_dir(dir, sizeof(dir))) {
        return;
    }
    static const char* const suffixes[] = {".ext.json", ".ext.json.lock", ".rollout.jsonl",
                                           ".json.lock"};
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        char path[PATH_MAX + 64];
        if (snprintf(path, sizeof(path), "%s/%s%s", dir, id, suffixes[i]) < (int)sizeof(path)) {
            (void)unlink(path);
        }
    }
}

int
pico_cli_store_delete(const char* id)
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
    if (pico_cli_store_tx_begin(pool) != 0) {
        goto done;
    }
    csilk_db_param_t find_params[] = {db_param_text(id), csilk_db_params_end()};
    csilk_json_t*    rows = csilk_db_query_param_json_typed(
        pool, "SELECT 1 AS x FROM cli_sessions WHERE id = ?", find_params);
    if (!rows) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    bool found = csilk_json_array_size(rows) > 0;
    csilk_json_free(rows);
    if (!found) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    csilk_db_param_t del_params[] = {db_param_text(id), csilk_db_params_end()};
    if (csilk_db_exec_param_typed(pool, "DELETE FROM cli_sessions WHERE id = ?", del_params) != 0) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    pico_cli_fts_delete_session(pool, id);
    /* Tombstone: never re-import the legacy backup after an explicit delete. */
    csilk_db_param_t mark[] = {
        db_param_text(id),
        db_param_i64((int64_t)time(NULL)),
        csilk_db_params_end(),
    };
    if (csilk_db_exec_param_typed(
            pool,
            "INSERT OR IGNORE INTO cli_session_imports (session_id, imported_at) VALUES (?, ?)",
            mark) != 0) {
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
        delete_aux_files(id);
        coding_compact_precompute_purge_session(id);
        coding_task_ledger_purge_session(id);
    }
    return rc;
}

/**
 * @file coding_session_store_import.c
 * @brief One-time import of legacy JSON session files into the SQLite store.
 *
 * Runs once when the store pool opens (after migrations). Each valid
 * <id>.json is inserted transactionally together with its cli_session_imports
 * ledger row, preserving the original timestamps/statistics. Imported files
 * are kept on disk as backups; the ledger tombstone prevents re-import after
 * delete. No rollout event is emitted for imports.
 */

#include "cli/session/coding_session_store_internal.h"

#include "cli/session/coding_session_priv.h"
#include "common/db.h"
#include "common/db_params.h"

#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static bool
import_table_has(csilk_db_pool_t* pool, const char* sql, const char* id)
{
    csilk_db_param_t params[] = {db_param_text(id), csilk_db_params_end()};
    csilk_json_t*    rows = csilk_db_query_param_json_typed(pool, sql, params);
    bool             exists = rows && csilk_json_array_size(rows) > 0;
    csilk_json_free(rows);
    return exists;
}

static int
import_one_file(csilk_db_pool_t* pool, const char* path, const char* id)
{
    size_t      len = 0;
    char*       raw = pico_cs_read_file_limited(path, 16 * 1024 * 1024, &len, NULL);
    if (!raw) {
        return -1;
    }
    csilk_json_t* root = csilk_json_parse(raw);
    free(raw);
    if (!root || !csilk_json_is_object(root)) {
        CSILK_LOG_W("cli session db: skipping malformed legacy session %s", path);
        csilk_json_free(root);
        return -1;
    }
    pico_cli_session_meta_t meta;
    pico_cs_parse_session_meta(root, &meta);
    if (!meta.id[0]) {
        snprintf(meta.id, sizeof(meta.id), "%s", id);
    }
    if (strcmp(meta.id, id) != 0) {
        /* Filename is authoritative for the ledger; mismatch means a corrupt file. */
        CSILK_LOG_W("cli session db: legacy session id mismatch (%s vs %s), skipping", meta.id, id);
        csilk_json_free(root);
        return -1;
    }
    const csilk_json_t* msgs = csilk_json_get(root, "messages");
    if (msgs && !csilk_json_is_array(msgs)) {
        msgs = NULL;
    }
    /* Recompute message_count from the actual payload (the normal save path does
     * the same); legacy files may omit or stale-record this field. */
    meta.message_count = (msgs && csilk_json_is_array(msgs)) ? (int)csilk_json_array_size(msgs) : 0;

    /* Preserve legacy timestamps; fall back to file mtime when unset. */
    struct stat st;
    if (stat(path, &st) == 0) {
        if (meta.updated_at <= 0) {
            meta.updated_at = (int64_t)st.st_mtime;
        }
        if (meta.updated_at_ms <= 0) {
            meta.updated_at_ms = (int64_t)st.st_mtime * 1000LL;
        }
    }
    if (meta.updated_at_ms <= 0 && meta.updated_at > 0) {
        meta.updated_at_ms = meta.updated_at * 1000LL;
    }
    if (meta.created_at <= 0) {
        meta.created_at = meta.updated_at;
    }

    int rc = -1;
    if (pico_cli_store_tx_begin(pool) != 0) {
        csilk_json_free(root);
        return -1;
    }
    if (import_table_has(pool, "SELECT 1 AS x FROM cli_sessions WHERE id = ?", id)) {
        /* Session already present (e.g. created after a prior partial import):
         * just record the tombstone so the file is never re-imported. */
        csilk_db_param_t mark[] = {
            db_param_text(id),
            db_param_i64((int64_t)time(NULL)),
            csilk_db_params_end(),
        };
        rc = csilk_db_exec_param_typed(
                 pool,
                 "INSERT OR IGNORE INTO cli_session_imports (session_id, imported_at) "
                 "VALUES (?, ?)",
                 mark) == 0
                 ? 0
                 : -1;
        if (rc == 0) {
            rc = pico_cli_store_tx_commit(pool);
        } else {
            pico_cli_store_tx_rollback(pool);
        }
        csilk_json_free(root);
        return rc;
    }
    if (pico_cli_store_insert_session_locked(pool, &meta, msgs, meta.created_at, meta.updated_at,
                                             meta.updated_at_ms, 0) != 0) {
        pico_cli_store_tx_rollback(pool);
        csilk_json_free(root);
        return -1;
    }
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
        csilk_json_free(root);
        return -1;
    }
    rc = pico_cli_store_tx_commit(pool);
    if (rc == 0) {
        CSILK_LOG_I("cli session db: imported legacy session %s", id);
    } else {
        pico_cli_store_tx_rollback(pool);
    }
    csilk_json_free(root);
    return rc;
}

void
pico_cli_store_import_legacy_locked(csilk_db_pool_t* pool)
{
    if (!pool) {
        return;
    }
    char dir[PATH_MAX];
    if (!pico_cs_get_session_dir(dir, sizeof(dir))) {
        return;
    }
    DIR* d = opendir(dir);
    if (!d) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        size_t nlen = strlen(ent->d_name);
        if (nlen <= 5 || strcmp(ent->d_name + nlen - 5, ".json") != 0) {
            continue;
        }
        if (nlen > 9 && strcmp(ent->d_name + nlen - 9, ".ext.json") == 0) {
            continue;
        }
        char id[64];
        size_t idlen = nlen - 5;
        if (idlen >= sizeof(id)) {
            continue;
        }
        memcpy(id, ent->d_name, idlen);
        id[idlen] = '\0';
        if (!pico_cs_is_safe_session_id(id)) {
            continue;
        }
        char full[PATH_MAX + 64];
        if (snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name) >= (int)sizeof(full)) {
            continue;
        }
        if (import_table_has(pool, "SELECT 1 AS x FROM cli_session_imports WHERE session_id = ?",
                             id)) {
            continue;
        }
        (void)import_one_file(pool, full, id);
    }
    closedir(d);
}

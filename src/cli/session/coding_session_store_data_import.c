/**
 * @file coding_session_store_data_import.c
 * @brief One-time import of the legacy desktop-catalog and memories JSON
 *        files into SQLite (cli_catalog_* / cli_memories).
 *
 * Runs when the store pool opens (after migrations, session and history
 * imports). Each legacy file is imported at most once, tracked by a
 * cli_data_imports tombstone marker ("projects.json", "thread_entries.json",
 * "plugins.json", "memories.json"); the original files are kept as backups.
 * A missing file is silently skipped (re-checked on a later open); a corrupt
 * file is tombstoned without importing so it is never retried.
 */

#include "cli/session/coding_session_store_internal.h"

#include "cli/config/coding_config_priv.h"
#include "cli/session/coding_session_priv.h"
#include "common/db.h"
#include "common/db_params.h"
#include "services/ai/coding/context/coding_memories_priv.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

bool
pico_cli_store_data_has_mark_locked(csilk_db_pool_t* pool, const char* marker)
{
    if (!pool || !marker) {
        return false;
    }
    csilk_db_param_t params[] = {db_param_text(marker), csilk_db_params_end()};
    csilk_json_t*    rows = csilk_db_query_param_json_typed(
        pool, "SELECT 1 AS x FROM cli_data_imports WHERE marker = ?", params);
    bool exists = rows && csilk_json_array_size(rows) > 0;
    csilk_json_free(rows);
    return exists;
}

void
pico_cli_store_data_set_mark_locked(csilk_db_pool_t* pool, const char* marker)
{
    if (!pool || !marker) {
        return;
    }
    csilk_db_param_t params[] = {
        db_param_text(marker), db_param_i64((int64_t)time(NULL)), csilk_db_params_end(),
    };
    (void)csilk_db_exec_param_typed(
        pool,
        "INSERT OR IGNORE INTO cli_data_imports (marker, imported_at) VALUES (?, ?)",
        params);
}

/* stat+read+parse. *out_missing: file absent/unreadable (retry later, no
 * tombstone). Returns the parsed doc (caller frees) or NULL on parse failure. */
static csilk_json_t*
import_read_doc(const char* path, bool* out_missing)
{
    *out_missing = false;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        *out_missing = true;
        return NULL;
    }
    size_t len = 0;
    char*  raw = pico_cs_read_file_limited(path, 4 * 1024 * 1024, &len, NULL);
    if (!raw) {
        *out_missing = true;
        return NULL;
    }
    csilk_json_t* doc = csilk_json_parse(raw);
    free(raw);
    return doc;
}

/* ------------------------------------------------------------------ */
/* desktop/projects.json                                               */
/* ------------------------------------------------------------------ */

static void
import_projects_file(csilk_db_pool_t* pool, const char* desktop_dir)
{
    char path[PATH_MAX + 32];
    if (snprintf(path, sizeof(path), "%s/projects.json", desktop_dir) >= (int)sizeof(path)) {
        return;
    }
    if (pico_cli_store_data_has_mark_locked(pool, "projects.json")) {
        return;
    }
    bool   missing = false;
    csilk_json_t* doc = import_read_doc(path, &missing);
    if (missing) {
        return;
    }
    if (!doc || !csilk_json_is_object(doc)) {
        /* Corrupt: tombstone so it is never retried; the file stays on disk. */
        pico_cli_store_data_set_mark_locked(pool, "projects.json");
        csilk_json_free(doc);
        return;
    }
    int rc = -1;
    if (pico_cli_store_tx_begin(pool) != 0) {
        csilk_json_free(doc);
        return;
    }
    const csilk_json_t* arr = csilk_json_get_array(doc, "projects");
    if (arr && csilk_json_is_array(arr)) {
        size_t n = csilk_json_array_size(arr);
        for (size_t i = 0; i < n; i++) {
            /* Invalid items are skipped, matching the legacy load loop. */
            (void)pico_cli_store_catalog_insert_project_item_locked(
                pool, csilk_json_array_get(arr, i));
        }
    }
    pico_cli_store_data_set_mark_locked(pool, "projects.json");
    /* The file existed, so the legacy backend would not bootstrap either. */
    pico_cli_store_data_set_mark_locked(pool, "catalog-initialized");
    rc = pico_cli_store_tx_commit(pool);
    csilk_json_free(doc);
    if (rc == 0) {
        CSILK_LOG_I("cli session db: imported legacy desktop projects catalog");
    }
}

/* ------------------------------------------------------------------ */
/* desktop/thread_entries.json                                         */
/* ------------------------------------------------------------------ */

static void
import_entries_file(csilk_db_pool_t* pool, const char* desktop_dir)
{
    char path[PATH_MAX + 32];
    if (snprintf(path, sizeof(path), "%s/thread_entries.json", desktop_dir) >=
        (int)sizeof(path)) {
        return;
    }
    if (pico_cli_store_data_has_mark_locked(pool, "thread_entries.json")) {
        return;
    }
    bool   missing = false;
    csilk_json_t* doc = import_read_doc(path, &missing);
    if (missing) {
        return;
    }
    if (!doc || !csilk_json_is_object(doc)) {
        pico_cli_store_data_set_mark_locked(pool, "thread_entries.json");
        csilk_json_free(doc);
        return;
    }
    int rc = -1;
    if (pico_cli_store_tx_begin(pool) != 0) {
        csilk_json_free(doc);
        return;
    }
    const csilk_json_t* map = csilk_json_get_object(doc, "entries");
    if (map && csilk_json_is_object(map)) {
        size_t mn = csilk_json_object_size(map);
        for (size_t mi = 0; mi < mn; mi++) {
            const csilk_json_t* val = csilk_json_get(map, csilk_json_object_key(map, mi));
            if (!val || !csilk_json_is_object(val)) {
                continue;
            }
            const char* cid = csilk_json_get_string(val, "connectionId");
            if (!cid || strcmp(cid, "local") != 0) {
                continue; /* only local entries were ever persisted */
            }
            (void)pico_cli_store_catalog_insert_entry_item_locked(pool, val);
        }
    }
    pico_cli_store_data_set_mark_locked(pool, "thread_entries.json");
    rc = pico_cli_store_tx_commit(pool);
    csilk_json_free(doc);
    if (rc == 0) {
        CSILK_LOG_I("cli session db: imported legacy desktop thread entries catalog");
    }
}

/* ------------------------------------------------------------------ */
/* desktop/plugins.json                                                */
/* ------------------------------------------------------------------ */

static void
import_plugins_file(csilk_db_pool_t* pool, const char* desktop_dir)
{
    char path[PATH_MAX + 32];
    if (snprintf(path, sizeof(path), "%s/plugins.json", desktop_dir) >= (int)sizeof(path)) {
        return;
    }
    if (pico_cli_store_data_has_mark_locked(pool, "plugins.json")) {
        return;
    }
    bool   missing = false;
    csilk_json_t* doc = import_read_doc(path, &missing);
    if (missing) {
        return;
    }
    if (!doc || !csilk_json_is_object(doc)) {
        pico_cli_store_data_set_mark_locked(pool, "plugins.json");
        csilk_json_free(doc);
        return;
    }
    int rc = -1;
    if (pico_cli_store_tx_begin(pool) != 0) {
        csilk_json_free(doc);
        return;
    }
    const csilk_json_t* arr = csilk_json_get_array(doc, "installed");
    if (arr && csilk_json_is_array(arr)) {
        size_t n = csilk_json_array_size(arr);
        for (size_t i = 0; i < n; i++) {
            (void)pico_cli_store_catalog_insert_plugin_item_locked(
                pool, csilk_json_array_get(arr, i));
        }
    }
    pico_cli_store_data_set_mark_locked(pool, "plugins.json");
    rc = pico_cli_store_tx_commit(pool);
    csilk_json_free(doc);
    if (rc == 0) {
        CSILK_LOG_I("cli session db: imported legacy desktop plugin registry");
    }
}

void
pico_cli_store_catalog_import_locked(csilk_db_pool_t* pool)
{
    if (!pool) {
        return;
    }
    char pico_home[PATH_MAX];
    if (!pico_cfg_get_pico_home(pico_home, sizeof(pico_home))) {
        return;
    }
    char desktop_dir[PATH_MAX + 32];
    if (snprintf(desktop_dir, sizeof(desktop_dir), "%s/desktop", pico_home) >=
        (int)sizeof(desktop_dir)) {
        return;
    }
    import_projects_file(pool, desktop_dir);
    import_entries_file(pool, desktop_dir);
    import_plugins_file(pool, desktop_dir);
}

/* ------------------------------------------------------------------ */
/* memories/memories.json                                              */
/* ------------------------------------------------------------------ */

void
pico_cli_store_memories_import_locked(csilk_db_pool_t* pool)
{
    if (!pool) {
        return;
    }
    if (pico_cli_store_data_has_mark_locked(pool, "memories.json")) {
        return;
    }
    char dir[PATH_MAX], file[PATH_MAX];
    if (!coding_memories_priv_get_store_path(dir, sizeof(dir), file, sizeof(file))) {
        return;
    }
    bool   missing = false;
    csilk_json_t* doc = import_read_doc(file, &missing);
    if (missing) {
        return;
    }
    if (!doc || !csilk_json_is_array(doc)) {
        pico_cli_store_data_set_mark_locked(pool, "memories.json");
        csilk_json_free(doc);
        return;
    }
    int  rc = -1;
    size_t imported = 0;
    if (pico_cli_store_tx_begin(pool) != 0) {
        csilk_json_free(doc);
        return;
    }
    size_t n = csilk_json_array_size(doc);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* o = csilk_json_array_get(doc, i);
        if (!o || !csilk_json_is_object(o)) {
            continue;
        }
        coding_memory_entry_t e;
        coding_memories_priv_parse_entry(o, &e);
        if (!e.id[0] || !e.content[0]) {
            continue;
        }
        char norm[1024];
        coding_memories_priv_normalize_text(e.content, norm, sizeof(norm));
        if (pico_cli_store_memories_insert_item_locked(pool, &e, norm) == 0) {
            imported++;
        }
    }
    pico_cli_store_data_set_mark_locked(pool, "memories.json");
    rc = pico_cli_store_tx_commit(pool);
    csilk_json_free(doc);
    if (rc == 0 && imported > 0) {
        CSILK_LOG_I("cli session db: imported legacy memories (%zu entries)", imported);
    }
}

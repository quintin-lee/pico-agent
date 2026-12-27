/**
 * @file coding_session_store_catalog.c
 * @brief Thread-host desktop catalog (projects / thread entries / plugin
 *        registry) in SQLite, replacing desktop/projects.json,
 *        thread_entries.json and plugins.json as the authoritative store.
 *
 * The list/save JSON shapes mirror the legacy file item objects so
 * thread_host can reuse its existing parsers and builders. The one-time JSON
 * import lives in coding_session_store_data_import.c; the per-item row
 * inserts below are shared by both paths.
 */

#include "cli/session/coding_session_store_internal.h"

#include "common/db.h"
#include "common/db_params.h"

#include <stdlib.h>
#include <string.h>

#define CATALOG_INIT_MARKER "catalog-initialized"

static void
add_str(csilk_json_t* o, const char* key, const char* v)
{
    csilk_json_add_string(o, key, (v && v[0]) ? v : "");
}

/* ------------------------------------------------------------------ */
/* Per-item row inserts (shared with the one-time JSON import).        */
/* ------------------------------------------------------------------ */

int
pico_cli_store_catalog_insert_project_item_locked(csilk_db_pool_t* pool, const csilk_json_t* it)
{
    const char* id = it ? csilk_json_get_string(it, "id") : NULL;
    const char* path = it ? csilk_json_get_string(it, "path") : NULL;
    if (!pool || !id || !id[0] || !path || !path[0]) {
        return -1;
    }
    csilk_db_param_t params[] = {
        db_param_text(id),
        db_param_text(csilk_json_get_string(it, "name")),
        db_param_text(path),
        db_param_i64(csilk_json_as_int64(csilk_json_get(it, "addedAt"), 0)),
        db_param_i64(csilk_json_as_int64(csilk_json_get(it, "lastOpenedAt"), 0)),
        db_param_i64(csilk_json_as_int64(csilk_json_get(it, "sortOrder"), 0)),
        csilk_db_params_end(),
    };
    return csilk_db_exec_param_typed(
        pool,
        "INSERT OR REPLACE INTO cli_catalog_projects "
        "(id, name, path, added_at, last_opened_at, sort_order) VALUES (?, ?, ?, ?, ?, ?)",
        params) == 0
        ? 0
        : -1;
}

int
pico_cli_store_catalog_insert_entry_item_locked(csilk_db_pool_t* pool, const csilk_json_t* it)
{
    const char* cid = it ? csilk_json_get_string(it, "connectionId") : NULL;
    const char* tid = it ? csilk_json_get_string(it, "threadId") : NULL;
    if (!pool || !cid || !cid[0] || !tid || !tid[0]) {
        return -1;
    }
    const char* sid = csilk_json_get_string(it, "sectionId");
    const char* sb = csilk_json_get_string(it, "sandboxMode");
    const char* ap = csilk_json_get_string(it, "approvalPolicy");
    bool has_section = sid && sid[0];
    bool has_sandbox = sb && sb[0];
    bool has_approval = ap && ap[0];
    csilk_db_param_t params[] = {
        db_param_text(cid),
        db_param_text(tid),
        db_param_i64(csilk_json_as_bool(csilk_json_get(it, "pinned"), false) ? 1 : 0),
        db_param_i64(has_section ? 1 : 0),
        db_param_text(has_section ? sid : ""),
        db_param_i64(csilk_json_as_bool(csilk_json_get(it, "archived"), false) ? 1 : 0),
        db_param_i64(csilk_json_as_int64(csilk_json_get(it, "lastViewedAt"), 0)),
        db_param_i64(csilk_json_as_int64(csilk_json_get(it, "sortOrder"), 0)),
        db_param_i64(has_sandbox ? 1 : 0),
        db_param_text(has_sandbox ? sb : ""),
        db_param_i64(has_approval ? 1 : 0),
        db_param_text(has_approval ? ap : ""),
        csilk_db_params_end(),
    };
    return csilk_db_exec_param_typed(
        pool,
        "INSERT OR REPLACE INTO cli_catalog_entries (connection_id, thread_id, pinned, "
        "has_section_id, section_id, archived, last_viewed_at, sort_order, has_sandbox, "
        "sandbox, has_approval, approval) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
        params) == 0
        ? 0
        : -1;
}

int
pico_cli_store_catalog_insert_plugin_item_locked(csilk_db_pool_t* pool, const csilk_json_t* it)
{
    const char* id = it ? csilk_json_get_string(it, "id") : NULL;
    if (!pool || !id || !id[0]) {
        return -1;
    }
    size_t jlen = 0;
    char* item_json = csilk_json_serialize((csilk_json_t*)it, &jlen);
    if (!item_json) {
        return -1;
    }
    csilk_db_param_t params[] = {
        db_param_text(id),
        db_param_i64(csilk_json_as_bool(csilk_json_get(it, "enabled"), false) ? 1 : 0),
        db_param_i64(csilk_json_as_int64(csilk_json_get(it, "installedAt"), 0)),
        db_param_text(item_json),
        csilk_db_params_end(),
    };
    int rc = csilk_db_exec_param_typed(
        pool,
        "INSERT OR REPLACE INTO cli_catalog_plugins "
        "(plugin_id, enabled, installed_at, item_json) VALUES (?, ?, ?, ?)",
        params);
    free(item_json);
    return rc == 0 ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* Public CRUD.                                                        */
/* ------------------------------------------------------------------ */

csilk_json_t*
pico_cli_store_catalog_projects_list(void)
{
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return NULL;
    }
    const csilk_db_param_t no_params[] = {csilk_db_params_end()};
    csilk_json_t* rows = csilk_db_query_param_json_typed(
        pool,
        "SELECT id, name, path, added_at, last_opened_at, sort_order "
        "FROM cli_catalog_projects ORDER BY rowid ASC",
        no_params);
    csilk_json_t* out = NULL;
    if (rows) {
        out = csilk_json_array();
        size_t n = csilk_json_array_size(rows);
        for (size_t i = 0; out && i < n; i++) {
            const csilk_json_t* r = csilk_json_array_get(rows, i);
            csilk_json_t* o = csilk_json_object();
            add_str(o, "id", csilk_json_get_string(r, "id"));
            add_str(o, "name", csilk_json_get_string(r, "name"));
            add_str(o, "path", csilk_json_get_string(r, "path"));
            csilk_json_add_int(o, "addedAt", db_get_int(r, "added_at"));
            csilk_json_add_int(o, "lastOpenedAt", db_get_int(r, "last_opened_at"));
            csilk_json_add_int(o, "sortOrder", db_get_int(r, "sort_order"));
            csilk_json_array_append(out, o);
        }
    }
    csilk_json_free(rows);
    pico_cli_store_unlock();
    return out;
}

int
pico_cli_store_catalog_save_projects(const csilk_json_t* projects_arr)
{
    if (!projects_arr || !csilk_json_is_array(projects_arr)) {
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
    const csilk_db_param_t no_params[] = {csilk_db_params_end()};
    if (csilk_db_exec_param_typed(pool, "DELETE FROM cli_catalog_projects", no_params) != 0) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    size_t n = csilk_json_array_size(projects_arr);
    for (size_t i = 0; i < n; i++) {
        if (pico_cli_store_catalog_insert_project_item_locked(
                pool, csilk_json_array_get(projects_arr, i)) != 0) {
            pico_cli_store_tx_rollback(pool);
            goto done;
        }
    }
    pico_cli_store_data_set_mark_locked(pool, CATALOG_INIT_MARKER);
    rc = pico_cli_store_tx_commit(pool);
done:
    pico_cli_store_unlock();
    return rc == 0 ? 0 : -1;
}

csilk_json_t*
pico_cli_store_catalog_entries_list(void)
{
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return NULL;
    }
    const csilk_db_param_t no_params[] = {csilk_db_params_end()};
    csilk_json_t* rows = csilk_db_query_param_json_typed(
        pool,
        "SELECT connection_id, thread_id, pinned, has_section_id, section_id, archived, "
        "last_viewed_at, sort_order, has_sandbox, sandbox, has_approval, approval "
        "FROM cli_catalog_entries ORDER BY rowid ASC",
        no_params);
    csilk_json_t* out = NULL;
    if (rows) {
        out = csilk_json_array();
        size_t n = csilk_json_array_size(rows);
        for (size_t i = 0; out && i < n; i++) {
            const csilk_json_t* r = csilk_json_array_get(rows, i);
            csilk_json_t* o = csilk_json_object();
            add_str(o, "connectionId", csilk_json_get_string(r, "connection_id"));
            add_str(o, "threadId", csilk_json_get_string(r, "thread_id"));
            csilk_json_add_bool(o, "pinned", db_get_bool(r, "pinned"));
            if (db_get_bool(r, "has_section_id")) {
                csilk_json_add_string(o, "sectionId", csilk_json_get_string(r, "section_id"));
            } else {
                csilk_json_add_null(o, "sectionId");
            }
            csilk_json_add_bool(o, "archived", db_get_bool(r, "archived"));
            int64_t lva = db_get_int(r, "last_viewed_at");
            if (lva > 0) {
                csilk_json_add_int(o, "lastViewedAt", lva);
            }
            csilk_json_add_int(o, "sortOrder", db_get_int(r, "sort_order"));
            if (db_get_bool(r, "has_sandbox")) {
                csilk_json_add_string(o, "sandboxMode", csilk_json_get_string(r, "sandbox"));
            }
            if (db_get_bool(r, "has_approval")) {
                csilk_json_add_string(o, "approvalPolicy", csilk_json_get_string(r, "approval"));
            }
            csilk_json_array_append(out, o);
        }
    }
    csilk_json_free(rows);
    pico_cli_store_unlock();
    return out;
}

int
pico_cli_store_catalog_save_entries(const csilk_json_t* entries_arr)
{
    if (!entries_arr || !csilk_json_is_array(entries_arr)) {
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
    const csilk_db_param_t no_params[] = {csilk_db_params_end()};
    if (csilk_db_exec_param_typed(pool, "DELETE FROM cli_catalog_entries", no_params) != 0) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    size_t n = csilk_json_array_size(entries_arr);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* it = csilk_json_array_get(entries_arr, i);
        const char* cid = it ? csilk_json_get_string(it, "connectionId") : NULL;
        if (!cid || strcmp(cid, "local") != 0) {
            continue; /* only local entries were ever persisted */
        }
        if (pico_cli_store_catalog_insert_entry_item_locked(pool, it) != 0) {
            pico_cli_store_tx_rollback(pool);
            goto done;
        }
    }
    rc = pico_cli_store_tx_commit(pool);
done:
    pico_cli_store_unlock();
    return rc == 0 ? 0 : -1;
}

csilk_json_t*
pico_cli_store_catalog_plugins_list(void)
{
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return NULL;
    }
    const csilk_db_param_t no_params[] = {csilk_db_params_end()};
    csilk_json_t* rows = csilk_db_query_param_json_typed(
        pool, "SELECT item_json FROM cli_catalog_plugins ORDER BY rowid ASC", no_params);
    csilk_json_t* out = NULL;
    if (rows) {
        out = csilk_json_array();
        size_t n = csilk_json_array_size(rows);
        for (size_t i = 0; out && i < n; i++) {
            const char* txt =
                csilk_json_get_string(csilk_json_array_get(rows, i), "item_json");
            if (!txt || !txt[0]) {
                continue;
            }
            csilk_json_t* item = csilk_json_parse(txt);
            if (item && csilk_json_is_object(item)) {
                csilk_json_array_append(out, item);
            } else {
                csilk_json_free(item);
            }
        }
    }
    csilk_json_free(rows);
    pico_cli_store_unlock();
    return out;
}

int
pico_cli_store_catalog_plugins_save(const csilk_json_t* installed_arr)
{
    if (!installed_arr || !csilk_json_is_array(installed_arr)) {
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
    const csilk_db_param_t no_params[] = {csilk_db_params_end()};
    if (csilk_db_exec_param_typed(pool, "DELETE FROM cli_catalog_plugins", no_params) != 0) {
        pico_cli_store_tx_rollback(pool);
        goto done;
    }
    size_t n = csilk_json_array_size(installed_arr);
    for (size_t i = 0; i < n; i++) {
        if (pico_cli_store_catalog_insert_plugin_item_locked(
                pool, csilk_json_array_get(installed_arr, i)) != 0) {
            pico_cli_store_tx_rollback(pool);
            goto done;
        }
    }
    rc = pico_cli_store_tx_commit(pool);
done:
    pico_cli_store_unlock();
    return rc == 0 ? 0 : -1;
}

int
pico_cli_store_catalog_initialized(void)
{
    pico_cli_store_lock();
    csilk_db_pool_t* pool = pico_cli_store_open_locked();
    if (!pool) {
        pico_cli_store_unlock();
        return -1;
    }
    csilk_db_param_t params[] = {
        db_param_text(CATALOG_INIT_MARKER), csilk_db_params_end(),
    };
    csilk_json_t* rows = csilk_db_query_param_json_typed(
        pool, "SELECT 1 AS x FROM cli_data_imports WHERE marker = ?", params);
    int v = -1;
    if (rows) {
        v = csilk_json_array_size(rows) > 0 ? 1 : 0;
        csilk_json_free(rows);
    }
    pico_cli_store_unlock();
    return v;
}

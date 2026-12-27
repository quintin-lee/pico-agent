/**
 * @file thread_host_catalog_json.c
 * @brief Legacy JSON desktop-catalog handling for thread_host.
 *
 * When the SQLite session store is available the catalog lives in sessions.db
 * (see coding_session_store_catalog.c) and this file is unused except for the
 * shared per-item appliers. The JSON loader below is the degraded-mode fallback
 * that keeps the pre-SQLite behavior: corrupt-file backup + version guards.
 */

#include "cli/app_server/host/thread_host_priv.h"
#include "cli/session/coding_session_priv.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int
backup_corrupt_file(thread_host_t* h, const char* path, const char* label)
{
    char dst[PATH_MAX + 64];
    snprintf(dst, sizeof(dst), "%s.corrupt-%lld", path, (long long)time(NULL));
    (void)rename(path, dst);
    char warn[PATH_MAX + 128];
    snprintf(warn, sizeof(warn), "corrupt %s backed up to %s", label, dst);
    th_add_warning(h, warn);
    return 0;
}

void
th_catalog_apply_project_item(thread_host_t* h, const csilk_json_t* it)
{
    const char* id = it ? csilk_json_get_string(it, "id") : NULL;
    const char* path = it ? csilk_json_get_string(it, "path") : NULL;
    const char* name = it ? csilk_json_get_string(it, "name") : NULL;
    if (!id || !path) {
        return;
    }
    bool created = false;
    th_project_t* p = th_ensure_project_locked(h, path, name, &created);
    if (p && created) {
        snprintf(p->id, sizeof(p->id), "%s", id);
        p->added_at = csilk_json_as_int64(csilk_json_get(it, "addedAt"), p->added_at);
        p->last_opened_at =
            csilk_json_as_int64(csilk_json_get(it, "lastOpenedAt"), p->last_opened_at);
        p->sort_order = (int)csilk_json_as_int64(csilk_json_get(it, "sortOrder"), p->sort_order);
    }
}

void
th_catalog_apply_entry_item(thread_host_t* h, const csilk_json_t* val)
{
    if (!val || !csilk_json_is_object(val)) {
        return;
    }
    const char* cid = csilk_json_get_string(val, "connectionId");
    const char* tid = csilk_json_get_string(val, "threadId");
    if (!tid || !tid[0] || !cid || strcmp(cid, "local") != 0) {
        return;
    }
    th_entry_t* e = th_upsert_entry_locked(h, tid);
    if (!e) {
        return;
    }
    e->pinned = csilk_json_as_bool(csilk_json_get(val, "pinned"), false);
    const char* sid = csilk_json_get_string(val, "sectionId");
    if (sid && sid[0]) {
        e->has_section_id = true;
        snprintf(e->section_id, sizeof(e->section_id), "%s", sid);
    }
    e->archived = csilk_json_as_bool(csilk_json_get(val, "archived"), false);
    e->last_viewed_at = csilk_json_as_int64(csilk_json_get(val, "lastViewedAt"), 0);
    e->sort_order = (int)csilk_json_as_int64(csilk_json_get(val, "sortOrder"), 0);
    const char* sb_s = csilk_json_get_string(val, "sandboxMode");
    if (sb_s && sb_s[0]) {
        ai_sandbox_mode_t sb_v;
        if (th_parse_sandbox_strict(sb_s, &sb_v)) {
            e->has_sandbox = true;
            e->sandbox = sb_v;
        } else {
            char w[256];
            snprintf(w, sizeof(w), "invalid sandboxMode '%s' for thread %s ignored", sb_s, tid);
            th_add_warning(h, w);
        }
    }
    const char* ap_s = csilk_json_get_string(val, "approvalPolicy");
    if (ap_s && ap_s[0]) {
        ai_approval_policy_t ap_v;
        if (th_parse_approval_strict(ap_s, &ap_v)) {
            e->has_approval = true;
            e->approval = ap_v;
        } else {
            char w[256];
            snprintf(w, sizeof(w), "invalid approvalPolicy '%s' for thread %s ignored", ap_s, tid);
            th_add_warning(h, w);
        }
    }
}

int
th_catalog_load_json_files(thread_host_t*    h,
                           const char*       proj_path,
                           const char*       ent_path,
                           bool*             out_need_bootstrap)
{
    *out_need_bootstrap = (access(proj_path, F_OK) != 0);
    if (!*out_need_bootstrap) {
        size_t len = 0;
        char* raw = pico_cs_read_file_limited(proj_path, 4 * 1024 * 1024, &len, NULL);
        csilk_json_t* doc = raw ? csilk_json_parse(raw) : NULL;
        free(raw);
        if (!doc || !csilk_json_is_object(doc)) {
            csilk_json_free(doc);
            backup_corrupt_file(h, proj_path, "projects.json");
            (void)th_catalog_save_projects(h);
        } else {
            int ver = (int)csilk_json_as_int64(csilk_json_get(doc, "version"), -1);
            if (ver != APP_HOST_CATALOG_VERSION) {
                csilk_json_free(doc);
                fprintf(stderr, "thread-host: unsupported projects.json version %d\n", ver);
                return -1;
            }
            const csilk_json_t* arr = csilk_json_get_array(doc, "projects");
            if (arr && csilk_json_is_array(arr)) {
                size_t n = csilk_json_array_size(arr);
                for (size_t i = 0; i < n; i++) {
                    th_catalog_apply_project_item(h, csilk_json_array_get(arr, i));
                }
            }
            csilk_json_free(doc);
        }
    }

    if (access(ent_path, F_OK) == 0) {
        size_t len = 0;
        char* raw = pico_cs_read_file_limited(ent_path, 4 * 1024 * 1024, &len, NULL);
        csilk_json_t* doc = raw ? csilk_json_parse(raw) : NULL;
        free(raw);
        if (!doc || !csilk_json_is_object(doc)) {
            csilk_json_free(doc);
            backup_corrupt_file(h, ent_path, "thread_entries.json");
            (void)th_catalog_save_entries(h);
        } else {
            int ver = (int)csilk_json_as_int64(csilk_json_get(doc, "version"), -1);
            if (ver != APP_HOST_CATALOG_VERSION) {
                csilk_json_free(doc);
                fprintf(stderr, "thread-host: unsupported thread_entries.json version %d\n", ver);
                return -1;
            }
            const csilk_json_t* map = csilk_json_get_object(doc, "entries");
            if (map && csilk_json_is_object(map)) {
                size_t mn = csilk_json_object_size(map);
                for (size_t mi = 0; mi < mn; mi++) {
                    const char* key = csilk_json_object_key(map, mi);
                    th_catalog_apply_entry_item(h, key ? csilk_json_get(map, key) : NULL);
                }
            }
            csilk_json_free(doc);
        }
    }
    return 0;
}

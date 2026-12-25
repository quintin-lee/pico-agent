#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/app_server_thread_ext_priv.h"
#include "cli/config/coding_config_priv.h"
#include "cli/session/coding_session_priv.h"
#include "services/ai/coding/worktree/coding_worktree.h"

#include <dirent.h>
#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

static bool
is_existing_dir(const char* raw_path, char* out_canon, size_t cap)
{
    if (!raw_path || !raw_path[0]) {
        return false;
    }
    if (!realpath(raw_path, out_canon)) {
        return false;
    }
    struct stat st;
    if (stat(out_canon, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }
    (void)cap;
    return true;
}

static void
extract_dir_basename(const char* path, char* out, size_t cap)
{
    const char* p = strrchr(path, '/');
    const char* name = (p && p[1]) ? (p + 1) : path;
    snprintf(out, cap, "%s", (name && name[0]) ? name : "project");
}

th_project_t*
th_find_project_by_id_locked(thread_host_t* h, const char* project_id)
{
    if (!project_id || !project_id[0]) {
        return NULL;
    }
    for (size_t i = 0; i < h->project_count; i++) {
        if (strcmp(h->projects[i].id, project_id) == 0) {
            return &h->projects[i];
        }
    }
    return NULL;
}

th_project_t*
th_find_project_by_path_locked(thread_host_t* h, const char* canon_path)
{
    if (!canon_path || !canon_path[0]) {
        return NULL;
    }
    for (size_t i = 0; i < h->project_count; i++) {
        if (strcmp(h->projects[i].path, canon_path) == 0) {
            return &h->projects[i];
        }
    }
    return NULL;
}

th_project_t*
th_ensure_project_locked(thread_host_t* h, const char* canon_path, const char* opt_name, bool* out_created)
{
    if (out_created) {
        *out_created = false;
    }
    th_project_t* existing = th_find_project_by_path_locked(h, canon_path);
    if (existing) {
        return existing;
    }
    if (h->project_count >= h->project_cap) {
        size_t ncap = h->project_cap ? h->project_cap * 2 : 16;
        th_project_t* np = (th_project_t*)realloc(h->projects, ncap * sizeof(*np));
        if (!np) {
            return NULL;
        }
        h->projects = np;
        h->project_cap = ncap;
    }
    th_project_t* p = &h->projects[h->project_count++];
    memset(p, 0, sizeof(*p));
    h->seq++;
    int64_t now = (int64_t)time(NULL);
    snprintf(p->id, sizeof(p->id), "proj_%lld_%u", (long long)now, h->seq);
    snprintf(p->connection_id, sizeof(p->connection_id), "local");
    snprintf(p->path, sizeof(p->path), "%s", canon_path);
    if (opt_name && opt_name[0]) {
        snprintf(p->name, sizeof(p->name), "%s", opt_name);
    } else {
        extract_dir_basename(canon_path, p->name, sizeof(p->name));
    }
    p->added_at = now;
    p->last_opened_at = now;
    p->sort_order = (int)h->project_count - 1;
    if (out_created) {
        *out_created = true;
    }
    return p;
}

th_entry_t*
th_find_entry_locked(thread_host_t* h, const char* thread_id)
{
    if (!thread_id || !thread_id[0]) {
        return NULL;
    }
    for (size_t i = 0; i < h->entry_count; i++) {
        if (strcmp(h->entries[i].thread_id, thread_id) == 0 &&
            strcmp(h->entries[i].connection_id, "local") == 0) {
            return &h->entries[i];
        }
    }
    return NULL;
}

th_entry_t*
th_upsert_entry_locked(thread_host_t* h, const char* thread_id)
{
    th_entry_t* ex = th_find_entry_locked(h, thread_id);
    if (ex) {
        return ex;
    }
    if (h->entry_count >= h->entry_cap) {
        size_t ncap = h->entry_cap ? h->entry_cap * 2 : 32;
        th_entry_t* ne = (th_entry_t*)realloc(h->entries, ncap * sizeof(*ne));
        if (!ne) {
            return NULL;
        }
        h->entries = ne;
        h->entry_cap = ncap;
    }
    th_entry_t* e = &h->entries[h->entry_count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->connection_id, sizeof(e->connection_id), "local");
    snprintf(e->thread_id, sizeof(e->thread_id), "%s", thread_id);
    return e;
}

void
th_remove_entry_locked(thread_host_t* h, const char* thread_id)
{
    for (size_t i = 0; i < h->entry_count; i++) {
        if (strcmp(h->entries[i].thread_id, thread_id) == 0) {
            h->entries[i] = h->entries[h->entry_count - 1];
            h->entry_count--;
            return;
        }
    }
}

csilk_json_t*
th_project_to_json(const th_project_t* p)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "id", p->id);
    csilk_json_add_string(o, "connectionId", p->connection_id);
    csilk_json_add_string(o, "kind", "local");
    csilk_json_add_string(o, "name", p->name);
    csilk_json_add_string(o, "path", p->path);
    csilk_json_add_int(o, "addedAt", p->added_at);
    csilk_json_add_int(o, "lastOpenedAt", p->last_opened_at);
    csilk_json_add_int(o, "sortOrder", p->sort_order);
    return o;
}

csilk_json_t*
th_entry_to_json(const th_entry_t* e)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "connectionId", e->connection_id);
    csilk_json_add_string(o, "threadId", e->thread_id);
    csilk_json_add_bool(o, "pinned", e->pinned);
    if (e->has_section_id && e->section_id[0]) {
        csilk_json_add_string(o, "sectionId", e->section_id);
    } else {
        csilk_json_add_null(o, "sectionId");
    }
    csilk_json_add_bool(o, "archived", e->archived);
    if (e->last_viewed_at > 0) {
        csilk_json_add_int(o, "lastViewedAt", e->last_viewed_at);
    }
    csilk_json_add_int(o, "sortOrder", e->sort_order);
    if (e->has_sandbox) {
        csilk_json_add_string(o, "sandboxMode", ai_sandbox_mode_to_string(e->sandbox));
    }
    if (e->has_approval) {
        csilk_json_add_string(o, "approvalPolicy", ai_approval_policy_to_string(e->approval));
    }
    return o;
}

int
th_catalog_save_projects(thread_host_t* h)
{
    char path[PATH_MAX + 32];
    snprintf(path, sizeof(path), "%s/projects.json", h->desktop_dir);
    csilk_json_t* root = csilk_json_object();
    csilk_json_add_int(root, "version", APP_HOST_CATALOG_VERSION);
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < h->project_count; i++) {
        csilk_json_array_append(arr, th_project_to_json(&h->projects[i]));
    }
    csilk_json_add_array(root, "projects", arr);
    int rc = th_write_json_atomic(path, root);
    csilk_json_free(root);
    return rc;
}

int
th_catalog_save_entries(thread_host_t* h)
{
    char path[PATH_MAX + 32];
    snprintf(path, sizeof(path), "%s/thread_entries.json", h->desktop_dir);
    csilk_json_t* root = csilk_json_object();
    csilk_json_add_int(root, "version", APP_HOST_CATALOG_VERSION);
    csilk_json_t* map = csilk_json_object();
    for (size_t i = 0; i < h->entry_count; i++) {
        if (strcmp(h->entries[i].connection_id, "local") != 0) {
            continue;
        }
        char key[140];
        snprintf(key, sizeof(key), "%s/%s", h->entries[i].connection_id, h->entries[i].thread_id);
        csilk_json_add_object(map, key, th_entry_to_json(&h->entries[i]));
    }
    csilk_json_add_object(root, "entries", map);
    int rc = th_write_json_atomic(path, root);
    csilk_json_free(root);
    return rc;
}

int
th_catalog_load(thread_host_t* h)
{
    if (pico_cs_ensure_dir_recursive(h->desktop_dir, 0700) != 0) {
        fprintf(stderr, "thread-host: failed to create catalog dir %s\n", h->desktop_dir);
        return -1;
    }
    if (pico_cs_ensure_dir_recursive(h->sessions_dir, 0700) != 0) {
        fprintf(stderr, "thread-host: failed to create sessions dir %s\n", h->sessions_dir);
        return -1;
    }

    char proj_path[PATH_MAX + 32];
    char ent_path[PATH_MAX + 32];
    snprintf(proj_path, sizeof(proj_path), "%s/projects.json", h->desktop_dir);
    snprintf(ent_path, sizeof(ent_path), "%s/thread_entries.json", h->desktop_dir);

    bool need_bootstrap = (access(proj_path, F_OK) != 0);
    if (!need_bootstrap) {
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
                    const csilk_json_t* it = csilk_json_array_get(arr, i);
                    const char* id = it ? csilk_json_get_string(it, "id") : NULL;
                    const char* path = it ? csilk_json_get_string(it, "path") : NULL;
                    const char* name = it ? csilk_json_get_string(it, "name") : NULL;
                    if (!id || !path) {
                        continue;
                    }
                    bool created = false;
                    th_project_t* p = th_ensure_project_locked(h, path, name, &created);
                    if (p && created) {
                        snprintf(p->id, sizeof(p->id), "%s", id);
                        p->added_at = csilk_json_as_int64(csilk_json_get(it, "addedAt"), p->added_at);
                        p->last_opened_at = csilk_json_as_int64(csilk_json_get(it, "lastOpenedAt"), p->last_opened_at);
                        p->sort_order = (int)csilk_json_as_int64(csilk_json_get(it, "sortOrder"), p->sort_order);
                    }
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
                    const csilk_json_t* val = key ? csilk_json_get(map, key) : NULL;
                    if (!val || !csilk_json_is_object(val)) {
                        continue;
                    }
                    const char* cid = csilk_json_get_string(val, "connectionId");
                    const char* tid = csilk_json_get_string(val, "threadId");
                    if (!tid || !tid[0] || !cid || strcmp(cid, "local") != 0) {
                        continue;
                    }
                    th_entry_t* e = th_upsert_entry_locked(h, tid);
                    if (!e) {
                        continue;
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
            }
            csilk_json_free(doc);
        }
    }

    th_refresh_session_cache_locked(h, true);
    if (need_bootstrap) {
        for (size_t i = 0; i < h->cache_count; i++) {
            char canon[PATH_MAX];
            if (is_existing_dir(h->cache[i].workspace_root, canon, sizeof(canon))) {
                (void)th_ensure_project_locked(h, canon, NULL, NULL);
            } else if (h->cache[i].workspace_root[0]) {
                char w[PATH_MAX + 96];
                snprintf(w, sizeof(w), "bootstrap skipped invalid workspace_root: %s", h->cache[i].workspace_root);
                th_add_warning(h, w);
            }
        }
        (void)th_catalog_save_projects(h);
    }
    /* Validate persisted policy entries against each project ceiling at startup */
    for (size_t i = 0; i < h->entry_count; i++) {
        th_entry_t* e = &h->entries[i];
        if (!e->has_sandbox && !e->has_approval) {
            continue;
        }
        const char* ppath = NULL;
        for (size_t j = 0; j < h->cache_count; j++) {
            if (strcmp(h->cache[j].thread_id, e->thread_id) == 0) {
                ppath = h->cache[j].workspace_root;
                break;
            }
        }
        if (ppath && ppath[0]) {
            bool clamped = false;
            char wb[256] = {0};
            ai_sandbox_mode_t esb;
            ai_approval_policy_t eap;
            th_resolve_effective_policy(h, ppath, e->has_sandbox, e->sandbox,
                                        e->has_approval, e->approval,
                                        &esb, &eap, &clamped, wb, sizeof(wb));
            if (clamped && wb[0]) {
                char msg[384];
                snprintf(msg, sizeof(msg), "thread %s: %s", e->thread_id, wb);
                th_add_warning(h, msg);
            }
        }
    }
    return 0;
}

th_project_t*
th_find_project_for_cwd_locked(thread_host_t* h, const char* cwd)
{
    if (!cwd || !cwd[0]) {
        return NULL;
    }
    th_project_t* p = th_find_project_by_path_locked(h, cwd);
    if (p) {
        return p;
    }
    char main_repo[PATH_MAX];
    if (coding_worktree_resolve_verified_main_repo(cwd, main_repo, sizeof(main_repo))) {
        return th_find_project_by_path_locked(h, main_repo);
    }
    return NULL;
}

void
th_catalog_free(thread_host_t* h)
{
    free(h->projects);
    h->projects = NULL;
    h->project_count = h->project_cap = 0;
    free(h->entries);
    h->entries = NULL;
    h->entry_count = h->entry_cap = 0;
    free(h->cache);
    h->cache = NULL;
    h->cache_count = h->cache_cap = 0;
    for (size_t i = 0; i < h->warning_count; i++) {
        free(h->warnings[i]);
        h->warnings[i] = NULL;
    }
    h->warning_count = 0;
}

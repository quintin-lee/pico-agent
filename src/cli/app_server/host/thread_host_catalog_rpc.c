#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/app_server_thread_ext_priv.h"
#include "cli/session/coding_session.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static int
cmp_projects(const void* a, const void* b)
{
    const th_project_t* pa = (const th_project_t*)a;
    const th_project_t* pb = (const th_project_t*)b;
    if (pa->sort_order != pb->sort_order) {
        return (pa->sort_order < pb->sort_order) ? -1 : 1;
    }
    if (pa->last_opened_at != pb->last_opened_at) {
        return (pb->last_opened_at > pa->last_opened_at) ? 1 : -1;
    }
    return strcmp(pa->id, pb->id);
}

void
th_handle_host_info(thread_host_t* h, const csilk_json_t* id_node)
{
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "version", "0.1.0");
    pthread_mutex_lock(&h->lock);
    csilk_json_add_string(res, "home", h->pico_home);
    csilk_json_t* warns = csilk_json_array();
    for (size_t i = 0; i < h->warning_count; i++) {
        csilk_json_array_append(warns, csilk_json_string_new(h->warnings[i]));
    }
    pthread_mutex_unlock(&h->lock);
    csilk_json_add_array(res, "catalogWarnings", warns);
    csilk_json_t* caps = csilk_json_object();
    csilk_json_add_bool(caps, "threads", true);
    csilk_json_add_bool(caps, "files", false);
    csilk_json_add_bool(caps, "worktrees", true);
    csilk_json_add_bool(caps, "skills", true);
    csilk_json_add_bool(caps, "plugins", true);
    csilk_json_add_bool(caps, "mcp", true);
    csilk_json_add_bool(caps, "execPolicy", true);
    csilk_json_add_bool(caps, "memories", true);
    csilk_json_add_bool(caps, "settings", true);
    csilk_json_add_bool(caps, "suggestions", true);
    csilk_json_add_bool(caps, "automations", false);
    csilk_json_add_bool(caps, "steer", true);
    csilk_json_add_bool(caps, "fork", true);
    csilk_json_add_bool(caps, "userInput", true);
    csilk_json_add_bool(caps, "approval", true);
    csilk_json_add_bool(caps, "localImage", true);
    csilk_json_add_object(res, "capabilities", caps);
    th_send_result(h, id_node, res);
}

void
th_handle_project_list(thread_host_t* h, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&h->lock);
    th_project_t* copy = NULL;
    size_t n = h->project_count;
    if (n > 0) {
        copy = (th_project_t*)malloc(n * sizeof(*copy));
        if (copy) {
            memcpy(copy, h->projects, n * sizeof(*copy));
        }
    }
    pthread_mutex_unlock(&h->lock);
    if (copy && n > 1) {
        qsort(copy, n, sizeof(*copy), cmp_projects);
    }
    csilk_json_t* arr = csilk_json_array();
    if (copy) {
        for (size_t i = 0; i < n; i++) {
            csilk_json_array_append(arr, th_project_to_json(&copy[i]));
        }
        free(copy);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "projects", arr);
    th_send_result(h, id_node, res);
}

void
th_handle_project_add(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* raw_path = params ? csilk_json_get_string(params, "path") : NULL;
    const char* name_in = params ? csilk_json_get_string(params, "name") : NULL;
    if (!raw_path || !raw_path[0]) {
        th_send_error(h, id_node, -32602, "path is required");
        return;
    }
    char canon[PATH_MAX];
    struct stat st;
    if (!realpath(raw_path, canon) || stat(canon, &st) != 0 || !S_ISDIR(st.st_mode)) {
        th_send_error(h, id_node, -32602, "path must be an existing directory");
        return;
    }
    char name_buf[128] = {0};
    if (name_in && name_in[0]) {
        snprintf(name_buf, sizeof(name_buf), "%s", name_in);
        th_trim_inplace(name_buf);
    }

    pthread_mutex_lock(&h->lock);
    bool created = false;
    th_project_t* p = th_ensure_project_locked(h, canon, name_buf[0] ? name_buf : NULL, &created);
    if (!p) {
        pthread_mutex_unlock(&h->lock);
        th_send_error(h, id_node, -32000, "out of memory");
        return;
    }
    if (!created) {
        p->last_opened_at = (int64_t)time(NULL);
    }
    csilk_json_t* pjson = th_project_to_json(p);
    (void)th_catalog_save_projects(h);
    pthread_mutex_unlock(&h->lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "project", pjson);
    th_send_result(h, id_node, res);
}

void
th_handle_project_rename(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* pid = params ? csilk_json_get_string(params, "projectId") : NULL;
    const char* name_in = params ? csilk_json_get_string(params, "name") : NULL;
    char name_buf[128] = {0};
    if (name_in) {
        snprintf(name_buf, sizeof(name_buf), "%s", name_in);
        th_trim_inplace(name_buf);
    }
    if (!pid || !pid[0] || !name_buf[0]) {
        th_send_error(h, id_node, -32602, "projectId and non-empty name are required");
        return;
    }
    pthread_mutex_lock(&h->lock);
    th_project_t* p = th_find_project_by_id_locked(h, pid);
    if (!p) {
        pthread_mutex_unlock(&h->lock);
        th_send_error(h, id_node, -32004, "project not found");
        return;
    }
    snprintf(p->name, sizeof(p->name), "%s", name_buf);
    csilk_json_t* pjson = th_project_to_json(p);
    (void)th_catalog_save_projects(h);
    pthread_mutex_unlock(&h->lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "project", pjson);
    th_send_result(h, id_node, res);
}

void
th_handle_project_touch(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* pid = params ? csilk_json_get_string(params, "projectId") : NULL;
    if (!pid || !pid[0]) {
        th_send_error(h, id_node, -32602, "projectId is required");
        return;
    }
    pthread_mutex_lock(&h->lock);
    th_project_t* p = th_find_project_by_id_locked(h, pid);
    if (!p) {
        pthread_mutex_unlock(&h->lock);
        th_send_error(h, id_node, -32004, "project not found");
        return;
    }
    p->last_opened_at = (int64_t)time(NULL);
    csilk_json_t* pjson = th_project_to_json(p);
    (void)th_catalog_save_projects(h);
    pthread_mutex_unlock(&h->lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "project", pjson);
    th_send_result(h, id_node, res);
}

void
th_handle_project_remove(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* pid = params ? csilk_json_get_string(params, "projectId") : NULL;
    if (!pid || !pid[0]) {
        th_send_error(h, id_node, -32602, "projectId is required");
        return;
    }
    char proj_path[PATH_MAX] = {0};
    char** to_stop = NULL;
    size_t stop_cnt = 0;

    pthread_mutex_lock(&h->lock);
    th_project_t* p = th_find_project_by_id_locked(h, pid);
    if (!p) {
        pthread_mutex_unlock(&h->lock);
        th_send_error(h, id_node, -32004, "project not found");
        return;
    }
    snprintf(proj_path, sizeof(proj_path), "%s", p->path);
    for (th_worker_t* w = h->workers; w; w = w->next) {
        if (strcmp(w->cwd, proj_path) != 0) {
            continue;
        }
        pthread_mutex_lock(&w->state_lock);
        bool busy = (w->state == TH_WORKER_RUNNING ||
                     w->state == TH_WORKER_WAITING_APPROVAL ||
                     w->state == TH_WORKER_WAITING_INPUT);
        pthread_mutex_unlock(&w->state_lock);
        if (busy) {
            pthread_mutex_unlock(&h->lock);
            for (size_t i = 0; i < stop_cnt; i++) {
                free(to_stop[i]);
            }
            free(to_stop);
            th_send_error(h, id_node, -32001, "project has an active running thread");
            return;
        }
        char** nt = (char**)realloc(to_stop, (stop_cnt + 1) * sizeof(*nt));
        if (nt) {
            to_stop = nt;
            to_stop[stop_cnt++] = strdup(w->thread_id);
        }
    }
    /* Remove project registration only (keep sessions & entries) */
    for (size_t i = 0; i < h->project_count; i++) {
        if (strcmp(h->projects[i].id, pid) == 0) {
            h->projects[i] = h->projects[h->project_count - 1];
            h->project_count--;
            break;
        }
    }
    (void)th_catalog_save_projects(h);
    pthread_mutex_unlock(&h->lock);

    for (size_t i = 0; i < stop_cnt; i++) {
        if (to_stop[i]) {
            th_worker_stop_detach(h, to_stop[i], APP_HOST_WORKER_STOP_TO_MS);
            free(to_stop[i]);
        }
    }
    free(to_stop);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

static bool
is_local_conn(const char* cid)
{
    return (!cid || !cid[0] || strcmp(cid, "local") == 0);
}

void
th_handle_meta_get(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* cid = params ? csilk_json_get_string(params, "connectionId") : NULL;
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    if (!is_local_conn(cid)) {
        th_send_error(h, id_node, -32602, "remote connection metadata is not stored in host catalog");
        return;
    }
    if (!tid || !tid[0] || !pico_cli_session_is_safe_id(tid)) {
        th_send_error(h, id_node, -32602, "valid threadId is required");
        return;
    }
    pthread_mutex_lock(&h->lock);
    th_entry_t* e = th_find_entry_locked(h, tid);
    csilk_json_t* ej = e ? th_entry_to_json(e) : NULL;
    pthread_mutex_unlock(&h->lock);

    csilk_json_t* res = csilk_json_object();
    if (ej) {
        csilk_json_add_object(res, "entry", ej);
    } else {
        csilk_json_add_null(res, "entry");
    }
    th_send_result(h, id_node, res);
}

void
th_handle_meta_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* cid = params ? csilk_json_get_string(params, "connectionId") : NULL;
    if (!is_local_conn(cid)) {
        th_send_error(h, id_node, -32602, "remote connection metadata is not stored in host catalog");
        return;
    }
    int limit = params ? (int)csilk_json_as_int64(csilk_json_get(params, "limit"), 200) : 200;
    if (limit <= 0 || limit > 500) {
        limit = 200;
    }
    pthread_mutex_lock(&h->lock);
    csilk_json_t* data = csilk_json_array();
    size_t n = h->entry_count < (size_t)limit ? h->entry_count : (size_t)limit;
    for (size_t i = 0; i < n; i++) {
        csilk_json_array_append(data, th_entry_to_json(&h->entries[i]));
    }
    pthread_mutex_unlock(&h->lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "data", data);
    csilk_json_add_null(res, "nextCursor");
    th_send_result(h, id_node, res);
}

void
th_handle_meta_set(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* cid = params ? csilk_json_get_string(params, "connectionId") : NULL;
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    if (!is_local_conn(cid)) {
        th_send_error(h, id_node, -32602, "remote connection metadata is not stored in host catalog");
        return;
    }
    if (!tid || !tid[0] || !pico_cli_session_is_safe_id(tid)) {
        th_send_error(h, id_node, -32602, "valid threadId is required");
        return;
    }
    const csilk_json_t* sb_node = csilk_json_get(params, "sandboxMode");
    const csilk_json_t* ap_node = csilk_json_get(params, "approvalPolicy");
    bool has_sb_upd = (sb_node != NULL && !csilk_json_is_null(sb_node));
    bool has_ap_upd = (ap_node != NULL && !csilk_json_is_null(ap_node));
    ai_sandbox_mode_t req_sb = AI_SANDBOX_WORKSPACE_WRITE;
    ai_approval_policy_t req_ap = AI_APPROVAL_ON_REQUEST;

    if (has_sb_upd && !th_parse_sandbox_strict(csilk_json_string_value(sb_node), &req_sb)) {
        th_send_error(h, id_node, -32602, "invalid sandboxMode");
        return;
    }
    if (has_ap_upd && !th_parse_approval_strict(csilk_json_string_value(ap_node), &req_ap)) {
        th_send_error(h, id_node, -32602, "invalid approvalPolicy");
        return;
    }

    char project_path[PATH_MAX] = {0};
    pthread_mutex_lock(&h->lock);
    for (size_t i = 0; i < h->cache_count; i++) {
        if (strcmp(h->cache[i].thread_id, tid) == 0) {
            snprintf(project_path, sizeof(project_path), "%s", h->cache[i].workspace_root);
            break;
        }
    }
    pthread_mutex_unlock(&h->lock);

    if (has_sb_upd || has_ap_upd) {
        ai_sandbox_mode_t eff_sb = AI_SANDBOX_WORKSPACE_WRITE;
        ai_approval_policy_t eff_ap = AI_APPROVAL_ON_REQUEST;
        bool clamped = false;
        th_resolve_effective_policy(h, project_path, has_sb_upd, req_sb, has_ap_upd, req_ap,
                                    &eff_sb, &eff_ap, &clamped, NULL, 0);
        if (clamped) {
            th_send_error(h, id_node, -32602, "cannot relax sandboxMode or approvalPolicy beyond effective policy");
            return;
        }
    }

    bool mirror_section = (csilk_json_get(params, "sectionId") != NULL);
    const char* new_sid = csilk_json_get_string(params, "sectionId");
    if (mirror_section) {
        char epath[PATH_MAX];
        if (app_server_thread_ext_priv_ext_path(tid, epath, sizeof(epath))) {
            int lfd = app_server_thread_ext_priv_lock(epath, true);
            csilk_json_t* edoc = app_server_thread_ext_priv_read_json_or_empty(epath);
            if (new_sid && new_sid[0]) {
                csilk_json_replace_object(edoc, "sectionId", csilk_json_string_new(new_sid));
            } else {
                csilk_json_replace_object(edoc, "sectionId", csilk_json_null());
            }
            (void)app_server_thread_ext_priv_write_json_atomic(epath, edoc);
            csilk_json_free(edoc);
            app_server_thread_ext_priv_unlock(lfd);
        }
    }

    pthread_mutex_lock(&h->lock);
    th_entry_t* e = th_upsert_entry_locked(h, tid);
    if (!e) {
        pthread_mutex_unlock(&h->lock);
        th_send_error(h, id_node, -32000, "out of memory");
        return;
    }
    const csilk_json_t* v = NULL;
    csilk_json_t* patch = csilk_json_object();
    if ((v = csilk_json_get(params, "pinned")) != NULL) {
        e->pinned = csilk_json_as_bool(v, false);
        csilk_json_add_bool(patch, "pinned", e->pinned);
    }
    if (mirror_section) {
        e->has_section_id = (new_sid && new_sid[0]);
        snprintf(e->section_id, sizeof(e->section_id), "%s", e->has_section_id ? new_sid : "");
        if (e->has_section_id) {
            csilk_json_add_string(patch, "sectionId", e->section_id);
        } else {
            csilk_json_add_null(patch, "sectionId");
        }
    }
    if ((v = csilk_json_get(params, "archived")) != NULL) {
        e->archived = csilk_json_as_bool(v, false);
        csilk_json_add_bool(patch, "archived", e->archived);
    }
    if ((v = csilk_json_get(params, "lastViewedAt")) != NULL) {
        e->last_viewed_at = csilk_json_as_int64(v, 0);
        csilk_json_add_int(patch, "lastViewedAt", e->last_viewed_at);
    }
    if ((v = csilk_json_get(params, "sortOrder")) != NULL) {
        e->sort_order = (int)csilk_json_as_int64(v, 0);
    }
    if (has_sb_upd) {
        e->has_sandbox = true;
        e->sandbox = req_sb;
    }
    if (has_ap_upd) {
        e->has_approval = true;
        e->approval = req_ap;
    }
    (void)th_catalog_save_entries(h);
    th_invalidate_session_cache_locked(h, tid);
    csilk_json_t* ej = th_entry_to_json(e);
    pthread_mutex_unlock(&h->lock);

    th_emit_thread_updated(h, tid, patch);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "entry", ej);
    th_send_result(h, id_node, res);
}

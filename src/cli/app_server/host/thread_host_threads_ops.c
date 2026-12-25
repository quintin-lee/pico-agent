#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/app_server_thread_ext_priv.h"
#include "cli/session/coding_session.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static bool
worker_is_busy(th_worker_t* w)
{
    pthread_mutex_lock(&w->state_lock);
    bool busy = (w->state == TH_WORKER_RUNNING ||
                 w->state == TH_WORKER_WAITING_APPROVAL ||
                 w->state == TH_WORKER_WAITING_INPUT ||
                 w->turn_start_pending);
    pthread_mutex_unlock(&w->state_lock);
    return busy;
}

void
th_handle_thread_fork(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!tid || !tid[0] || !pico_cli_session_is_safe_id(tid)) {
        th_send_error(h, id_node, -32602, "valid threadId is required");
        return;
    }
    th_worker_t* w = th_worker_find_retain(h, tid);
    if (w) {
        bool busy = worker_is_busy(w);
        th_worker_release(w);
        if (busy) {
            th_send_error(h, id_node, -32001, "cannot fork thread while turn is active");
            return;
        }
        /* Stop idle worker before copying session file under flock */
        th_worker_stop_detach(h, tid, APP_HOST_WORKER_STOP_TO_MS);
    }

    pico_cli_session_meta_t meta;
    csilk_json_t* hist = NULL;
    if (pico_cli_session_fork(tid, &meta, &hist) != 0) {
        csilk_json_free(hist);
        th_send_error(h, id_node, -32004, "thread not found");
        return;
    }
    csilk_json_free(hist);
    if (name && name[0]) {
        char nbuf[128];
        snprintf(nbuf, sizeof(nbuf), "%s", name);
        th_trim_inplace(nbuf);
        if (nbuf[0]) {
            (void)pico_cli_session_rename(meta.id, nbuf);
            snprintf(meta.title, sizeof(meta.title), "%s", nbuf);
        }
    }

    pthread_mutex_lock(&h->lock);
    th_entry_t* src_e = th_find_entry_locked(h, tid);
    th_entry_t* dst_e = th_upsert_entry_locked(h, meta.id);
    if (dst_e && src_e) {
        dst_e->has_sandbox = src_e->has_sandbox;
        dst_e->sandbox = src_e->sandbox;
        dst_e->has_approval = src_e->has_approval;
        dst_e->approval = src_e->approval;
        (void)th_catalog_save_entries(h);
    }
    th_refresh_session_cache_locked(h, false);
    th_project_t* p = th_find_project_for_cwd_locked(h, meta.workspace_root);
    th_session_cache_t sc_copy;
    memset(&sc_copy, 0, sizeof(sc_copy));
    snprintf(sc_copy.thread_id, sizeof(sc_copy.thread_id), "%s", meta.id);
    snprintf(sc_copy.title, sizeof(sc_copy.title), "%s", meta.title);
    snprintf(sc_copy.workspace_root, sizeof(sc_copy.workspace_root), "%s", meta.workspace_root);
    snprintf(sc_copy.forked_from, sizeof(sc_copy.forked_from), "%s", meta.forked_from);
    sc_copy.created_at = meta.created_at;
    sc_copy.updated_at = meta.updated_at;
    sc_copy.message_count = meta.message_count;
    csilk_json_t* tj = th_build_thread_json(h, &sc_copy, dst_e, p ? p->id : "", "idle");
    pthread_mutex_unlock(&h->lock);

    csilk_json_t* notif = csilk_json_object();
    csilk_json_add_object(notif, "thread", csilk_json_copy(tj));
    th_send_notification(h, "thread/started", notif);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "thread", tj);
    th_send_result(h, id_node, res);
}

void
th_handle_thread_name_set(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    const char* raw_name = params ? csilk_json_get_string(params, "name") : NULL;
    char name_buf[128] = {0};
    if (raw_name) {
        snprintf(name_buf, sizeof(name_buf), "%s", raw_name);
        th_trim_inplace(name_buf);
    }
    if (!tid || !tid[0] || !pico_cli_session_is_safe_id(tid) || !name_buf[0]) {
        th_send_error(h, id_node, -32602, "valid threadId and non-empty name are required");
        return;
    }

    const char* cur_rt = "idle";
    th_worker_t* w = th_worker_find_retain(h, tid);
    if (w) {
        /* Forward to loaded worker so in-memory srv->session_title stays synchronized. */
        pthread_mutex_lock(&w->state_lock);
        w->inflight_ctrl_ops++;
        pthread_mutex_unlock(&w->state_lock);

        csilk_json_t* rp = csilk_json_object();
        csilk_json_add_string(rp, "session_id", tid);
        csilk_json_add_string(rp, "title", name_buf);
        csilk_json_t* rres = NULL;
        char werr[256] = {0};
        int wrc = th_worker_rpc(w, "session/rename", rp, APP_HOST_WORKER_CTRL_TO_MS, &rres, NULL, werr, sizeof(werr));
        csilk_json_free(rres);

        pthread_mutex_lock(&w->state_lock);
        w->inflight_ctrl_ops--;
        w->last_active_ms = th_now_ms();
        cur_rt = th_runtime_name(w->state, w->last_turn_error);
        pthread_mutex_unlock(&w->state_lock);
        th_worker_release(w);

        if (wrc != 0) {
            th_send_error(h, id_node, -32000, werr[0] ? werr : "worker rename failed");
            return;
        }
    } else if (pico_cli_session_rename(tid, name_buf) != 0) {
        th_send_error(h, id_node, -32004, "thread not found");
        return;
    }

    pthread_mutex_lock(&h->lock);
    th_invalidate_session_cache_locked(h, tid);
    th_refresh_session_cache_locked(h, false);
    th_entry_t* e = th_find_entry_locked(h, tid);
    th_session_cache_t sc_copy;
    memset(&sc_copy, 0, sizeof(sc_copy));
    char proj_id[64] = {0};
    for (size_t i = 0; i < h->cache_count; i++) {
        if (strcmp(h->cache[i].thread_id, tid) == 0) {
            sc_copy = h->cache[i];
            th_project_t* p = th_find_project_for_cwd_locked(h, sc_copy.workspace_root);
            if (p) snprintf(proj_id, sizeof(proj_id), "%s", p->id);
            break;
        }
    }
    snprintf(sc_copy.thread_id, sizeof(sc_copy.thread_id), "%s", tid);
    snprintf(sc_copy.title, sizeof(sc_copy.title), "%s", name_buf);
    csilk_json_t* tj = th_build_thread_json(h, &sc_copy, e, proj_id, cur_rt);
    pthread_mutex_unlock(&h->lock);

    csilk_json_t* patch = csilk_json_object();
    csilk_json_add_string(patch, "title", name_buf);
    th_emit_thread_updated(h, tid, patch);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "thread", tj);
    th_send_result(h, id_node, res);
}

void
th_handle_thread_archive(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params, bool archive)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    if (!tid || !tid[0] || !pico_cli_session_is_safe_id(tid)) {
        th_send_error(h, id_node, -32602, "valid threadId is required");
        return;
    }
    if (archive) {
        th_worker_t* w = th_worker_find_retain(h, tid);
        if (w) {
            bool busy = worker_is_busy(w);
            th_worker_release(w);
            if (busy) {
                th_send_error(h, id_node, -32001, "cannot archive thread while turn is active");
                return;
            }
            th_worker_stop_detach(h, tid, APP_HOST_WORKER_STOP_TO_MS);
        }
    }
    pthread_mutex_lock(&h->lock);
    th_refresh_session_cache_locked(h, false);
    th_session_cache_t sc_copy;
    memset(&sc_copy, 0, sizeof(sc_copy));
    bool found = false;
    char proj_id[64] = {0};
    for (size_t i = 0; i < h->cache_count; i++) {
        if (strcmp(h->cache[i].thread_id, tid) == 0) {
            sc_copy = h->cache[i];
            th_project_t* p = th_find_project_for_cwd_locked(h, sc_copy.workspace_root);
            if (p) snprintf(proj_id, sizeof(proj_id), "%s", p->id);
            found = true;
            break;
        }
    }
    if (!found) {
        pthread_mutex_unlock(&h->lock);
        th_send_error(h, id_node, -32004, "thread not found");
        return;
    }
    th_entry_t* e = th_upsert_entry_locked(h, tid);
    if (e) {
        e->archived = archive;
        (void)th_catalog_save_entries(h);
    }
    csilk_json_t* tj = th_build_thread_json(h, &sc_copy, e, proj_id, "idle");
    pthread_mutex_unlock(&h->lock);

    csilk_json_t* an = csilk_json_object();
    csilk_json_add_string(an, "threadId", tid);
    csilk_json_add_bool(an, "archived", archive);
    th_send_notification(h, "thread/archived", an);

    csilk_json_t* patch = csilk_json_object();
    csilk_json_add_bool(patch, "archived", archive);
    th_emit_thread_updated(h, tid, patch);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "thread", tj);
    th_send_result(h, id_node, res);
}

void
th_handle_thread_delete(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    if (!tid || !tid[0] || !pico_cli_session_is_safe_id(tid)) {
        th_send_error(h, id_node, -32602, "valid threadId is required");
        return;
    }
    th_worker_t* w = th_worker_find_retain(h, tid);
    if (w) {
        bool busy = worker_is_busy(w);
        th_worker_release(w);
        if (busy) {
            th_send_error(h, id_node, -32001, "cannot delete thread while turn is active");
            return;
        }
        th_worker_stop_detach(h, tid, APP_HOST_WORKER_STOP_TO_MS);
    }
    if (pico_cli_session_delete(tid) != 0) {
        th_send_error(h, id_node, -32004, "thread not found");
        return;
    }
    pthread_mutex_lock(&h->lock);
    th_remove_entry_locked(h, tid);
    (void)th_catalog_save_entries(h);
    th_invalidate_session_cache_locked(h, tid);
    th_refresh_session_cache_locked(h, false);
    pthread_mutex_unlock(&h->lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

void
th_handle_section_rpc(thread_host_t* h, const csilk_json_t* id_node, const char* method, const csilk_json_t* params)
{
    char spath[PATH_MAX];
    if (!app_server_thread_ext_priv_sections_path(spath, sizeof(spath))) {
        th_send_error(h, id_node, -32000, "failed to resolve sections path");
        return;
    }
    if (strcmp(method, "threadSection/list") == 0) {
        int lfd = app_server_thread_ext_priv_lock(spath, false);
        csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(spath);
        app_server_thread_ext_priv_unlock(lfd);
        csilk_json_t* arr = csilk_json_get_array(doc, "sections");
        csilk_json_t* data = arr ? csilk_json_copy(arr) : csilk_json_array();
        csilk_json_free(doc);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_array(res, "data", data);
        csilk_json_add_null(res, "nextCursor");
        th_send_result(h, id_node, res);
        return;
    }
    if (strcmp(method, "threadSection/create") == 0) {
        const char* name = params ? csilk_json_get_string(params, "name") : NULL;
        if (!name || !name[0]) { th_send_error(h, id_node, -32602, "name is required"); return; }
        char sid[64];
        app_server_thread_ext_priv_gen_id("sec", sid, sizeof(sid));
        csilk_json_t* sec = csilk_json_object();
        csilk_json_add_string(sec, "id", sid);
        csilk_json_add_string(sec, "name", name);
        const csilk_json_t* app = csilk_json_get(params, "appearance");
        if (app && csilk_json_is_object(app)) csilk_json_add_object(sec, "appearance", csilk_json_copy((csilk_json_t*)app));
        else csilk_json_add_null(sec, "appearance");
        pthread_mutex_lock(&h->lock);
        int lfd = app_server_thread_ext_priv_lock(spath, true);
        csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(spath);
        csilk_json_t* arr = csilk_json_get_array(doc, "sections");
        csilk_json_t* next = arr ? csilk_json_copy(arr) : csilk_json_array();
        csilk_json_array_append(next, csilk_json_copy(sec));
        csilk_json_replace_object(doc, "sections", next);
        (void)app_server_thread_ext_priv_write_json_atomic(spath, doc);
        csilk_json_free(doc);
        app_server_thread_ext_priv_unlock(lfd);
        pthread_mutex_unlock(&h->lock);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_object(res, "section", sec);
        th_send_result(h, id_node, res);
        return;
    }
    if (strcmp(method, "threadSection/update") == 0) {
        const char* sid = params ? csilk_json_get_string(params, "sectionId") : NULL;
        const char* name = params ? csilk_json_get_string(params, "name") : NULL;
        if (!sid || !sid[0] || !name || !name[0]) { th_send_error(h, id_node, -32602, "sectionId and name are required"); return; }
        csilk_json_t* updated = NULL;
        pthread_mutex_lock(&h->lock);
        int lfd = app_server_thread_ext_priv_lock(spath, true);
        csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(spath);
        csilk_json_t* arr = csilk_json_get_array(doc, "sections");
        csilk_json_t* next = csilk_json_array();
        if (arr) {
            size_t n = csilk_json_array_size(arr);
            for (size_t i = 0; i < n; i++) {
                const csilk_json_t* it = csilk_json_array_get(arr, i);
                const char* id = csilk_json_get_string(it, "id");
                if (id && strcmp(id, sid) == 0) {
                    csilk_json_t* cp = csilk_json_copy((csilk_json_t*)it);
                    csilk_json_replace_object(cp, "name", csilk_json_string_new(name));
                    const csilk_json_t* app = csilk_json_get(params, "appearance");
                    if (app) csilk_json_replace_object(cp, "appearance", csilk_json_copy((csilk_json_t*)app));
                    updated = csilk_json_copy(cp);
                    csilk_json_array_append(next, cp);
                } else {
                    csilk_json_array_append(next, csilk_json_copy((csilk_json_t*)it));
                }
            }
        }
        if (updated) {
            csilk_json_replace_object(doc, "sections", next);
            (void)app_server_thread_ext_priv_write_json_atomic(spath, doc);
        } else {
            csilk_json_free(next);
        }
        csilk_json_free(doc);
        app_server_thread_ext_priv_unlock(lfd);
        pthread_mutex_unlock(&h->lock);
        if (!updated) { th_send_error(h, id_node, -32004, "section not found"); return; }
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_object(res, "section", updated);
        th_send_result(h, id_node, res);
        return;
    }
    if (strcmp(method, "threadSection/delete") == 0) {
        const char* sid = params ? csilk_json_get_string(params, "sectionId") : NULL;
        if (!sid || !sid[0]) { th_send_error(h, id_node, -32602, "sectionId is required"); return; }
        pthread_mutex_lock(&h->lock);
        int lfd = app_server_thread_ext_priv_lock(spath, true);
        csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(spath);
        csilk_json_t* arr = csilk_json_get_array(doc, "sections");
        csilk_json_t* next = csilk_json_array();
        if (arr) {
            size_t n = csilk_json_array_size(arr);
            for (size_t i = 0; i < n; i++) {
                const csilk_json_t* it = csilk_json_array_get(arr, i);
                const char* id = csilk_json_get_string(it, "id");
                if (id && strcmp(id, sid) == 0) continue;
                csilk_json_array_append(next, csilk_json_copy((csilk_json_t*)it));
            }
        }
        csilk_json_replace_object(doc, "sections", next);
        (void)app_server_thread_ext_priv_write_json_atomic(spath, doc);
        csilk_json_free(doc);
        app_server_thread_ext_priv_unlock(lfd);
        pthread_mutex_unlock(&h->lock);
        th_send_result(h, id_node, csilk_json_object());
        return;
    }
    if (strcmp(method, "thread/section/move") == 0) {
        const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
        const char* sid = params ? csilk_json_get_string(params, "sectionId") : NULL;
        const char* before_tid = params ? csilk_json_get_string(params, "beforeThreadId") : NULL;
        char epath[PATH_MAX];
        if (!tid || !pico_cli_session_is_safe_id(tid) ||
            !app_server_thread_ext_priv_ext_path(tid, epath, sizeof(epath))) {
            th_send_error(h, id_node, -32602, "invalid threadId");
            return;
        }
        int lfd = app_server_thread_ext_priv_lock(epath, true);
        csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(epath);
        if (sid && sid[0]) csilk_json_replace_object(doc, "sectionId", csilk_json_string_new(sid));
        else csilk_json_replace_object(doc, "sectionId", csilk_json_null());
        (void)app_server_thread_ext_priv_write_json_atomic(epath, doc);
        csilk_json_free(doc);
        app_server_thread_ext_priv_unlock(lfd);

        pthread_mutex_lock(&h->lock);
        th_entry_t* e = th_upsert_entry_locked(h, tid);
        if (e) {
            e->has_section_id = (sid && sid[0]);
            snprintf(e->section_id, sizeof(e->section_id), "%s", e->has_section_id ? sid : "");
            if (before_tid && before_tid[0]) {
                th_entry_t* be = th_find_entry_locked(h, before_tid);
                e->sort_order = be ? (be->sort_order - 1) : e->sort_order;
            }
            (void)th_catalog_save_entries(h);
        }
        th_invalidate_session_cache_locked(h, tid);
        pthread_mutex_unlock(&h->lock);

        csilk_json_t* notif = csilk_json_object();
        csilk_json_add_string(notif, "threadId", tid);
        if (sid && sid[0]) csilk_json_add_string(notif, "sectionId", sid);
        else csilk_json_add_null(notif, "sectionId");
        th_send_notification(h, "thread/section/changed", notif);

        csilk_json_t* patch = csilk_json_object();
        if (sid && sid[0]) csilk_json_add_string(patch, "sectionId", sid);
        else csilk_json_add_null(patch, "sectionId");
        th_emit_thread_updated(h, tid, patch);
        th_send_result(h, id_node, csilk_json_object());
    }
}

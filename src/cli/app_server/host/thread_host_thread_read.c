#include "cli/app_server/host/thread_host_priv.h"
#include "cli/session/coding_session.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

static bool
lookup_project_for_tid(thread_host_t* h, const char* tid, char* out_path, size_t pcap, char* out_pid, size_t pidcap)
{
    pthread_mutex_lock(&h->lock);
    th_refresh_session_cache_locked(h, false);
    bool found = false;
    for (size_t i = 0; i < h->cache_count; i++) {
        if (strcmp(h->cache[i].thread_id, tid) == 0) {
            if (out_path) snprintf(out_path, pcap, "%s", h->cache[i].workspace_root);
            th_project_t* p = th_find_project_for_cwd_locked(h, h->cache[i].workspace_root);
            if (out_pid) snprintf(out_pid, pidcap, "%s", p ? p->id : "");
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&h->lock);
    return found;
}

void
th_handle_thread_read(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    bool include_turns = params ? csilk_json_as_bool(csilk_json_get(params, "includeTurns"), true) : true;
    if (!tid || !tid[0] || !pico_cli_session_is_safe_id(tid)) {
        th_send_error(h, id_node, -32602, "valid threadId is required");
        return;
    }

    char proj_id[64] = {0};
    char proj_path[PATH_MAX] = {0};
    if (!lookup_project_for_tid(h, tid, proj_path, sizeof(proj_path), proj_id, sizeof(proj_id))) {
        th_send_error(h, id_node, -32004, "thread not found");
        return;
    }

    csilk_json_t* turns = NULL;
    csilk_json_t* th_norm = NULL;
    th_worker_t* w = th_worker_find_retain(h, tid);
    if (w) {
        pthread_mutex_lock(&w->state_lock);
        w->inflight_ctrl_ops++;
        const char* rt = th_runtime_name(w->state, w->last_turn_error);
        pthread_mutex_unlock(&w->state_lock);

        csilk_json_t* wp = csilk_json_object();
        csilk_json_add_string(wp, "threadId", tid);
        csilk_json_add_bool(wp, "includeTurns", include_turns);
        csilk_json_t* wres = NULL;
        char werr[256] = {0};
        int wrc = th_worker_rpc(w, "thread/read", wp, APP_HOST_WORKER_CTRL_TO_MS, &wres, NULL, werr, sizeof(werr));

        pthread_mutex_lock(&w->state_lock);
        w->inflight_ctrl_ops--;
        w->last_active_ms = th_now_ms();
        pthread_mutex_unlock(&w->state_lock);
        th_worker_release(w);

        if (wrc != 0 || !wres) {
            csilk_json_free(wres);
            th_send_error(h, id_node, -32000, werr[0] ? werr : "worker thread/read failed");
            return;
        }
        const csilk_json_t* wt = csilk_json_get_object(wres, "thread");
        if (wt && include_turns) {
            const csilk_json_t* wt_turns = csilk_json_get_array(wt, "turns");
            turns = wt_turns ? csilk_json_copy((csilk_json_t*)wt_turns) : csilk_json_array();
        }
        pthread_mutex_lock(&h->lock);
        th_refresh_session_cache_locked(h, false);
        th_entry_t* e = th_find_entry_locked(h, tid);
        th_session_cache_t sc_copy;
        memset(&sc_copy, 0, sizeof(sc_copy));
        for (size_t i = 0; i < h->cache_count; i++) {
            if (strcmp(h->cache[i].thread_id, tid) == 0) { sc_copy = h->cache[i]; break; }
        }
        if (wt) {
            const char* t = csilk_json_get_string(wt, "title");
            if (t) snprintf(sc_copy.title, sizeof(sc_copy.title), "%s", t);
            sc_copy.message_count = (int)csilk_json_as_int64(csilk_json_get(wt, "message_count"), sc_copy.message_count);
            sc_copy.total_tokens = (int)csilk_json_as_int64(csilk_json_get(wt, "total_tokens"), sc_copy.total_tokens);
            sc_copy.updated_at = csilk_json_as_int64(csilk_json_get(wt, "updated_at"), sc_copy.updated_at);
        }
        snprintf(sc_copy.thread_id, sizeof(sc_copy.thread_id), "%s", tid);
        th_norm = th_build_thread_json(h, &sc_copy, e, proj_id, rt);
        pthread_mutex_unlock(&h->lock);
        csilk_json_free(wres);
    } else {
        pico_cli_session_meta_t meta;
        csilk_json_t* hist = NULL;
        if (pico_cli_session_load(tid, &meta, &hist) != 0) {
            csilk_json_free(hist);
            th_send_error(h, id_node, -32004, "thread not found");
            return;
        }
        if (include_turns) {
            turns = hist ? hist : csilk_json_array();
        } else {
            csilk_json_free(hist);
        }
        pthread_mutex_lock(&h->lock);
        th_entry_t* e = th_find_entry_locked(h, tid);
        th_session_cache_t sc_copy;
        memset(&sc_copy, 0, sizeof(sc_copy));
        snprintf(sc_copy.thread_id, sizeof(sc_copy.thread_id), "%s", meta.id);
        snprintf(sc_copy.title, sizeof(sc_copy.title), "%s", meta.title);
        snprintf(sc_copy.workspace_root, sizeof(sc_copy.workspace_root), "%s", meta.workspace_root);
        snprintf(sc_copy.provider, sizeof(sc_copy.provider), "%s", meta.provider);
        snprintf(sc_copy.model, sizeof(sc_copy.model), "%s", meta.model);
        snprintf(sc_copy.git_branch, sizeof(sc_copy.git_branch), "%s", meta.git_branch);
        snprintf(sc_copy.git_commit, sizeof(sc_copy.git_commit), "%s", meta.git_commit);
        snprintf(sc_copy.forked_from, sizeof(sc_copy.forked_from), "%s", meta.forked_from);
        sc_copy.created_at = meta.created_at;
        sc_copy.updated_at = meta.updated_at;
        sc_copy.message_count = meta.message_count;
        sc_copy.total_tokens = meta.total_tokens;
        th_norm = th_build_thread_json(h, &sc_copy, e, proj_id, "idle");
        pthread_mutex_unlock(&h->lock);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "thread", th_norm);
    if (include_turns) {
        csilk_json_add_array(res, "turns", turns ? turns : csilk_json_array());
    }
    th_send_result(h, id_node, res);
}

void
th_handle_thread_resume(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    if (!tid || !tid[0] || !pico_cli_session_is_safe_id(tid)) {
        th_send_error(h, id_node, -32602, "valid threadId is required");
        return;
    }
    char proj_id[64] = {0};
    char proj_path[PATH_MAX] = {0};
    if (!lookup_project_for_tid(h, tid, proj_path, sizeof(proj_path), proj_id, sizeof(proj_id))) {
        th_send_error(h, id_node, -32004, "thread not found");
        return;
    }
    th_worker_t* w = NULL;
    char werr[256] = {0};
    if (th_worker_ensure(h, tid, proj_path, &w, werr, sizeof(werr)) != 0) {
        th_send_error(h, id_node, -32000, werr[0] ? werr : "failed to start worker");
        return;
    }
    pthread_mutex_lock(&w->state_lock);
    const char* rt = th_runtime_name(w->state, w->last_turn_error);
    bool has_ctx = w->has_context_stats;
    int ctx_tok = w->context_tokens;
    int ctx_win = w->context_window;
    int ctx_pct = w->context_pct;
    int cmp_cnt = w->compact_count;
    pthread_mutex_unlock(&w->state_lock);
    th_worker_release(w);

    pthread_mutex_lock(&h->lock);
    th_entry_t* e = th_find_entry_locked(h, tid);
    th_session_cache_t sc_copy;
    memset(&sc_copy, 0, sizeof(sc_copy));
    for (size_t i = 0; i < h->cache_count; i++) {
        if (strcmp(h->cache[i].thread_id, tid) == 0) { sc_copy = h->cache[i]; break; }
    }
    csilk_json_t* tj = th_build_thread_json(h, &sc_copy, e, proj_id, rt);
    pthread_mutex_unlock(&h->lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "thread", tj);
    if (has_ctx) {
        csilk_json_add_int(res, "contextTokens", ctx_tok);
        csilk_json_add_int(res, "contextWindow", ctx_win);
        csilk_json_add_int(res, "contextPct", ctx_pct);
        csilk_json_add_int(res, "compactCount", cmp_cnt);
    }
    th_send_result(h, id_node, res);
}

#include "cli/app_server/host/thread_host_repo_priv.h"
#include "cli/session/coding_session.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

csilk_json_t*
th_worktree_to_json(const coding_worktree_info_t* w)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "name", w->name);
    csilk_json_add_string(o, "branch", w->branch);
    csilk_json_add_string(o, "path", w->path);
    csilk_json_add_string(o, "headCommit", w->head_commit);
    csilk_json_add_string(o, "baseRepo", w->base_repo);
    csilk_json_add_bool(o, "isMain", w->is_main);
    csilk_json_add_bool(o, "isManaged", w->is_managed);
    csilk_json_add_bool(o, "isDetached", w->is_detached);
    csilk_json_add_bool(o, "isDirty", w->is_dirty);
    csilk_json_add_int(o, "dirtyCount", w->dirty_count);
    csilk_json_add_int(o, "aheadCount", w->ahead_count);
    csilk_json_add_int(o, "behindCount", w->behind_count);
    return o;
}

static const char*
wt_target_param(const csilk_json_t* params)
{
    if (!params) return NULL;
    const char* s = csilk_json_get_string(params, "name");
    if (!s || !s[0]) s = csilk_json_get_string(params, "path");
    return (s && s[0]) ? s : NULL;
}

static bool
workers_in_path_busy_or_stop(thread_host_t* h, const char* path, bool stop_idle)
{
    char tids[64][64];
    size_t n = 0;
    pthread_mutex_lock(&h->lock);
    for (th_worker_t* w = h->workers; w; w = w->next) {
        if (strcmp(w->cwd, path) == 0) {
            pthread_mutex_lock(&w->state_lock);
            bool busy = (w->state == TH_WORKER_RUNNING ||
                         w->state == TH_WORKER_WAITING_APPROVAL ||
                         w->state == TH_WORKER_WAITING_INPUT ||
                         w->turn_start_pending);
            pthread_mutex_unlock(&w->state_lock);
            if (busy) {
                pthread_mutex_unlock(&h->lock);
                return true;
            }
            if (n < 64) snprintf(tids[n++], sizeof(tids[0]), "%s", w->thread_id);
        }
    }
    pthread_mutex_unlock(&h->lock);
    if (stop_idle) {
        for (size_t i = 0; i < n; i++) {
            th_worker_stop_detach(h, tids[i], APP_HOST_WORKER_STOP_TO_MS);
        }
    }
    return false;
}

void
th_handle_wt_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    coding_worktree_info_t items[64];
    size_t cnt = 0;
    if (coding_worktree_list(t.proj_path, items, 64, &cnt, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32000, err[0] ? err : "worktree list failed");
        return;
    }
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_array_append(arr, th_worktree_to_json(&items[i]));
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "worktrees", arr);
    th_send_result(h, id_node, res);
}

void
th_handle_wt_create(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    if (t.sandbox == AI_SANDBOX_READ_ONLY) {
        th_send_error(h, id_node, -32003, "worktree creation disallowed in read-only sandbox");
        return;
    }
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    const char* base_ref = params ? csilk_json_get_string(params, "baseRef") : NULL;
    if ((!base_ref || !base_ref[0]) && params) base_ref = csilk_json_get_string(params, "base_ref");
    coding_worktree_info_t info;
    if (coding_worktree_create(t.proj_path, name, base_ref, &info, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32000, err[0] ? err : "worktree create failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "worktree", th_worktree_to_json(&info));
    th_send_result(h, id_node, res);
}

void
th_handle_wt_diff(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    const char* target = wt_target_param(params);
    if (!target) target = t.is_worktree ? t.cwd : NULL;
    if (!target) {
        th_send_error(h, id_node, -32602, "worktree name or path is required");
        return;
    }
    char *diff = NULL, *stat = NULL;
    bool trunc = false;
    if (coding_worktree_diff(t.proj_path, target, &diff, &stat, err, sizeof(err)) != 0) {
        free(diff); free(stat);
        th_send_error(h, id_node, -32000, err[0] ? err : "worktree diff failed");
        return;
    }
    th_sanitize_utf8_cap(&diff, TH_DIFF_MAX_BYTES, &trunc);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "stat", stat ? stat : "");
    csilk_json_add_string(res, "diff", diff ? diff : "");
    csilk_json_add_bool(res, "truncated", trunc);
    free(diff); free(stat);
    th_send_result(h, id_node, res);
}

void
th_handle_wt_apply(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    bool dry_run = params ? csilk_json_as_bool(csilk_json_get(params, "dryRun"), false) : false;
    if (!dry_run && params && csilk_json_get(params, "dry_run")) {
        dry_run = csilk_json_as_bool(csilk_json_get(params, "dry_run"), false);
    }
    if (!dry_run && t.sandbox == AI_SANDBOX_READ_ONLY) {
        th_send_error(h, id_node, -32003, "worktree apply disallowed in read-only sandbox");
        return;
    }
    const char* target = wt_target_param(params);
    if (!target) target = t.is_worktree ? t.cwd : NULL;
    if (!target) {
        th_send_error(h, id_node, -32602, "worktree name or path is required");
        return;
    }
    if (coding_worktree_apply(t.proj_path, target, dry_run, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32000, err[0] ? err : "worktree apply failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "dryRun", dry_run);
    th_send_result(h, id_node, res);
}

void
th_handle_wt_merge(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    if (t.sandbox == AI_SANDBOX_READ_ONLY) {
        th_send_error(h, id_node, -32003, "worktree merge disallowed in read-only sandbox");
        return;
    }
    const char* target = wt_target_param(params);
    if (!target) target = t.is_worktree ? t.cwd : NULL;
    if (!target) {
        th_send_error(h, id_node, -32602, "worktree name or path is required");
        return;
    }
    bool squash = params ? csilk_json_as_bool(csilk_json_get(params, "squash"), false) : false;
    bool del_after = params ? csilk_json_as_bool(csilk_json_get(params, "deleteAfter"), false) : false;
    const char* msg = params ? csilk_json_get_string(params, "message") : NULL;
    coding_worktree_info_t info;
    if (del_after && coding_worktree_resolve_target(t.proj_path, target, &info, err, sizeof(err)) == 0) {
        if (workers_in_path_busy_or_stop(h, info.path, true)) {
            th_send_error(h, id_node, -32001, "cannot remove worktree while a thread turn is active");
            return;
        }
    }
    if (coding_worktree_merge(t.proj_path, target, squash, msg, del_after, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32000, err[0] ? err : "worktree merge failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

void
th_handle_wt_remove(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    if (t.sandbox == AI_SANDBOX_READ_ONLY) {
        th_send_error(h, id_node, -32003, "worktree remove disallowed in read-only sandbox");
        return;
    }
    const char* target = wt_target_param(params);
    if (!target) {
        th_send_error(h, id_node, -32602, "worktree name or path is required");
        return;
    }
    coding_worktree_info_t info;
    if (coding_worktree_resolve_target(t.proj_path, target, &info, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32004, err[0] ? err : "worktree not found");
        return;
    }
    if (workers_in_path_busy_or_stop(h, info.path, true)) {
        th_send_error(h, id_node, -32001, "cannot remove worktree while a thread turn is active");
        return;
    }
    bool force = params ? csilk_json_as_bool(csilk_json_get(params, "force"), false) : false;
    bool del_br = params ? csilk_json_as_bool(csilk_json_get(params, "deleteBranch"), force) : force;
    if (coding_worktree_remove(t.proj_path, target, force, del_br, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32000, err[0] ? err : "worktree remove failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

void
th_handle_wt_clean(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    if (t.sandbox == AI_SANDBOX_READ_ONLY) {
        th_send_error(h, id_node, -32003, "worktree clean disallowed in read-only sandbox");
        return;
    }
    coding_worktree_info_t items[64];
    size_t cnt = 0;
    if (coding_worktree_list(t.proj_path, items, 64, &cnt, err, sizeof(err)) == 0) {
        for (size_t i = 0; i < cnt; i++) {
            if (items[i].is_managed && workers_in_path_busy_or_stop(h, items[i].path, true)) {
                th_send_error(h, id_node, -32001, "cannot clean worktrees while a turn is active");
                return;
            }
        }
    }
    bool force = params ? csilk_json_as_bool(csilk_json_get(params, "force"), false) : false;
    size_t removed = 0;
    if (coding_worktree_clean(t.proj_path, force, &removed, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32000, err[0] ? err : "worktree clean failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_int(res, "removed", (int64_t)removed);
    th_send_result(h, id_node, res);
}

void
th_handle_thread_handoff(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* mode = params ? csilk_json_get_string(params, "mode") : NULL;
    if (!mode || !mode[0]) mode = "to-worktree";
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err)) || !t.thread_id[0]) {
        th_send_error(h, id_node, -32602, err[0] ? err : "valid threadId is required");
        return;
    }
    if (strcmp(mode, "apply-to-main") == 0) {
        if (!t.is_worktree) { th_send_error(h, id_node, -32602, "thread is not in a worktree"); return; }
        th_handle_wt_apply(h, id_node, params);
        return;
    }
    if (strcmp(mode, "merge-to-main") == 0) {
        if (!t.is_worktree) { th_send_error(h, id_node, -32602, "thread is not in a worktree"); return; }
        th_handle_wt_merge(h, id_node, params);
        return;
    }
    if (strcmp(mode, "to-worktree") != 0) {
        th_send_error(h, id_node, -32602, "unsupported handoff mode");
        return;
    }
    if (t.sandbox == AI_SANDBOX_READ_ONLY) {
        th_send_error(h, id_node, -32003, "handoff to worktree disallowed in read-only sandbox");
        return;
    }
    if (workers_in_path_busy_or_stop(h, t.cwd, false)) {
        th_send_error(h, id_node, -32001, "cannot handoff while a turn is active");
        return;
    }
    th_worker_stop_detach(h, t.thread_id, APP_HOST_WORKER_STOP_TO_MS);

    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    const char* base_ref = params ? csilk_json_get_string(params, "baseRef") : NULL;
    bool carry = params ? csilk_json_as_bool(csilk_json_get(params, "carryChanges"), false) : false;

    coding_worktree_info_t wt;
    if (coding_worktree_create(t.proj_path, name, base_ref, &wt, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32000, err[0] ? err : "worktree create failed");
        return;
    }
    bool carried = false;
    if (carry) {
        char *patch = NULL, *perr = NULL;
        int ec = -1;
        char* dargv[] = {"git", "diff", "HEAD", NULL};
        if (th_exec_argv(t.cwd, dargv, NULL, 0, TH_EXEC_TIMEOUT_MS, TH_CMD_MAX_BYTES,
                         &patch, &perr, &ec, NULL, err, sizeof(err)) == 0 && ec == 0 && patch && patch[0]) {
            char *aout = NULL, *aerr = NULL;
            int aec = -1;
            char* aargv[] = {"git", "apply", "--whitespace=nowarn", "-", NULL};
            if (th_exec_argv(wt.path, aargv, patch, strlen(patch), TH_EXEC_TIMEOUT_MS, 4096,
                             &aout, &aerr, &aec, NULL, err, sizeof(err)) != 0 || aec != 0) {
                (void)coding_worktree_remove(t.proj_path, wt.name, true, true, NULL, 0);
                th_send_error(h, id_node, -32000, (aerr && aerr[0]) ? aerr : "failed to apply carried changes");
                free(patch); free(perr); free(aout); free(aerr);
                return;
            }
            free(aout); free(aerr);
            carried = true;
        }
        free(patch); free(perr);
    }
    pico_cli_session_meta_t meta;
    csilk_json_t* hist = NULL;
    if (pico_cli_session_fork(t.thread_id, &meta, &hist) != 0) {
        csilk_json_free(hist);
        (void)coding_worktree_remove(t.proj_path, wt.name, true, true, NULL, 0);
        th_send_error(h, id_node, -32000, "failed to fork session for handoff");
        return;
    }
    snprintf(meta.workspace_root, sizeof(meta.workspace_root), "%s", wt.path);
    snprintf(meta.git_branch, sizeof(meta.git_branch), "%.*s", (int)(sizeof(meta.git_branch) - 1), wt.branch);
    snprintf(meta.git_commit, sizeof(meta.git_commit), "%s", wt.head_commit);
    (void)pico_cli_session_save(&meta, hist);
    csilk_json_free(hist);

    pthread_mutex_lock(&h->lock);
    th_entry_t* src_e = th_find_entry_locked(h, t.thread_id);
    th_entry_t* dst_e = th_upsert_entry_locked(h, meta.id);
    if (dst_e && src_e) {
        dst_e->has_sandbox = src_e->has_sandbox; dst_e->sandbox = src_e->sandbox;
        dst_e->has_approval = src_e->has_approval; dst_e->approval = src_e->approval;
        (void)th_catalog_save_entries(h);
    }
    th_refresh_session_cache_locked(h, false);
    th_session_cache_t sc_copy;
    memset(&sc_copy, 0, sizeof(sc_copy));
    snprintf(sc_copy.thread_id, sizeof(sc_copy.thread_id), "%s", meta.id);
    snprintf(sc_copy.title, sizeof(sc_copy.title), "%s", meta.title);
    snprintf(sc_copy.workspace_root, sizeof(sc_copy.workspace_root), "%s", wt.path);
    snprintf(sc_copy.git_branch, sizeof(sc_copy.git_branch), "%.*s", (int)(sizeof(sc_copy.git_branch) - 1), wt.branch);
    snprintf(sc_copy.git_commit, sizeof(sc_copy.git_commit), "%s", wt.head_commit);
    snprintf(sc_copy.forked_from, sizeof(sc_copy.forked_from), "%s", meta.forked_from);
    sc_copy.created_at = meta.created_at;
    sc_copy.updated_at = meta.updated_at;
    sc_copy.message_count = meta.message_count;
    csilk_json_t* tj = th_build_thread_json(h, &sc_copy, dst_e, t.proj_id, "idle");
    pthread_mutex_unlock(&h->lock);

    csilk_json_t* notif = csilk_json_object();
    csilk_json_add_object(notif, "thread", csilk_json_copy(tj));
    th_send_notification(h, "thread/started", notif);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "mode", mode);
    csilk_json_add_bool(res, "carriedChanges", carried);
    csilk_json_add_object(res, "thread", tj);
    csilk_json_add_object(res, "worktree", th_worktree_to_json(&wt));
    th_send_result(h, id_node, res);
}

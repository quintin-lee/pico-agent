#include "cli/app_server/host/thread_host_repo_priv.h"
#include "cli/session/coding_session.h"
#include "services/ai/coding/context/coding_context.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

bool
th_resolve_repo_target(thread_host_t*      h,
                       const csilk_json_t* params,
                       th_repo_target_t*   out,
                       char*               err_buf,
                       size_t              err_cap)
{
    memset(out, 0, sizeof(*out));
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    const char* pid = params ? csilk_json_get_string(params, "projectId") : NULL;
    const char* cwd_in = params ? csilk_json_get_string(params, "cwd") : NULL;
    bool has_cat_sb = false, has_cat_ap = false;
    ai_sandbox_mode_t cat_sb = AI_SANDBOX_WORKSPACE_WRITE;
    ai_approval_policy_t cat_ap = AI_APPROVAL_ON_REQUEST;

    pthread_mutex_lock(&h->lock);
    if (tid && tid[0]) {
        if (!pico_cli_session_is_safe_id(tid)) {
            pthread_mutex_unlock(&h->lock);
            snprintf(err_buf, err_cap, "invalid threadId");
            return false;
        }
        th_refresh_session_cache_locked(h, false);
        for (size_t i = 0; i < h->cache_count; i++) {
            if (strcmp(h->cache[i].thread_id, tid) == 0) {
                th_project_t* p = th_find_project_for_cwd_locked(h, h->cache[i].workspace_root);
                if (!p) {
                    pthread_mutex_unlock(&h->lock);
                    snprintf(err_buf, err_cap, "thread project is not registered");
                    return false;
                }
                snprintf(out->proj_id, sizeof(out->proj_id), "%s", p->id);
                snprintf(out->proj_path, sizeof(out->proj_path), "%s", p->path);
                snprintf(out->cwd, sizeof(out->cwd), "%s", h->cache[i].workspace_root);
                snprintf(out->thread_id, sizeof(out->thread_id), "%s", tid);
                th_entry_t* e = th_find_entry_locked(h, tid);
                if (e) {
                    has_cat_sb = e->has_sandbox; cat_sb = e->sandbox;
                    has_cat_ap = e->has_approval; cat_ap = e->approval;
                }
                break;
            }
        }
        if (!out->cwd[0]) {
            pthread_mutex_unlock(&h->lock);
            snprintf(err_buf, err_cap, "thread not found");
            return false;
        }
    } else if (pid && pid[0]) {
        th_project_t* p = th_find_project_by_id_locked(h, pid);
        if (!p) {
            pthread_mutex_unlock(&h->lock);
            snprintf(err_buf, err_cap, "project not found");
            return false;
        }
        snprintf(out->proj_id, sizeof(out->proj_id), "%s", p->id);
        snprintf(out->proj_path, sizeof(out->proj_path), "%s", p->path);
        snprintf(out->cwd, sizeof(out->cwd), "%s", p->path);
    } else if (cwd_in && cwd_in[0]) {
        char canon[PATH_MAX];
        if (!realpath(cwd_in, canon)) {
            pthread_mutex_unlock(&h->lock);
            snprintf(err_buf, err_cap, "cwd does not exist");
            return false;
        }
        th_project_t* p = th_find_project_for_cwd_locked(h, canon);
        if (!p) {
            pthread_mutex_unlock(&h->lock);
            snprintf(err_buf, err_cap, "cwd is not a registered project or verified worktree");
            return false;
        }
        snprintf(out->proj_id, sizeof(out->proj_id), "%s", p->id);
        snprintf(out->proj_path, sizeof(out->proj_path), "%s", p->path);
        snprintf(out->cwd, sizeof(out->cwd), "%s", canon);
    } else {
        pthread_mutex_unlock(&h->lock);
        snprintf(err_buf, err_cap, "threadId, projectId, or registered cwd is required");
        return false;
    }
    pthread_mutex_unlock(&h->lock);

    out->is_worktree = (strcmp(out->cwd, out->proj_path) != 0);
    th_resolve_effective_policy(h, out->proj_path, has_cat_sb, cat_sb, has_cat_ap, cat_ap,
                                &out->sandbox, &out->approval, NULL, NULL, 0);
    return true;
}

static void
handle_git_diff(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    const char* mode = params ? csilk_json_get_string(params, "mode") : NULL;
    if (!mode || !mode[0]) mode = "working";
    char *branch = NULL, *status = NULL, *diff = NULL;
    bool trunc = false;
    (void)coding_get_git_diff(t.cwd, &branch, &status, strcmp(mode, "working") == 0 ? &diff : NULL);
    if (strcmp(mode, "staged") == 0 || strcmp(mode, "unstaged") == 0) {
        char* argv_st[] = {"git", "diff", "--cached", NULL};
        char* argv_un[] = {"git", "diff", NULL};
        int ec = 0;
        (void)th_exec_argv(t.cwd, strcmp(mode, "staged") == 0 ? argv_st : argv_un,
                           NULL, 0, TH_EXEC_TIMEOUT_MS, TH_DIFF_MAX_BYTES,
                           &diff, NULL, &ec, &trunc, NULL, 0);
    } else if (strcmp(mode, "worktree") == 0) {
        char* wt_stat = NULL;
        if (coding_worktree_diff(t.proj_path, t.cwd, &diff, &wt_stat, err, sizeof(err)) != 0) {
            free(branch); free(status); free(diff); free(wt_stat);
            th_send_error(h, id_node, -32000, err[0] ? err : "worktree diff failed");
            return;
        }
        if (wt_stat && wt_stat[0]) { free(status); status = wt_stat; } else free(wt_stat);
    }
    th_sanitize_utf8_cap(&diff, TH_DIFF_MAX_BYTES, &trunc);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "cwd", t.cwd);
    csilk_json_add_string(res, "branch", branch ? branch : "");
    csilk_json_add_string(res, "status", status ? status : "");
    csilk_json_add_string(res, "diff", diff ? diff : "");
    csilk_json_add_string(res, "mode", mode);
    csilk_json_add_bool(res, "isWorktree", t.is_worktree);
    csilk_json_add_bool(res, "truncated", trunc);
    free(branch); free(status); free(diff);
    th_send_result(h, id_node, res);
}

static void
handle_git_stage_or_discard(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params, bool discard)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    if (t.sandbox == AI_SANDBOX_READ_ONLY) {
        th_send_error(h, id_node, -32003, "git mutation disallowed in read-only sandbox");
        return;
    }
    const char* rel = params ? csilk_json_get_string(params, "path") : NULL;
    if (!th_is_safe_rel_repo_path(rel)) {
        th_send_error(h, id_node, -32602, "invalid relative repo path");
        return;
    }
    bool unstage = (!discard && params) ? csilk_json_as_bool(csilk_json_get(params, "unstage"), false) : false;
    char *out = NULL, *ebuf = NULL;
    int ec = -1;
    if (discard) {
        char* ls_argv[] = {"git", "ls-files", "--others", "--exclude-standard", "--", (char*)rel, NULL};
        if (th_exec_argv(t.cwd, ls_argv, NULL, 0, TH_EXEC_TIMEOUT_MS, 4096, &out, &ebuf, &ec, NULL, err, sizeof(err)) == 0 &&
            ec == 0 && out && out[0]) {
            char joined[PATH_MAX], real_target[PATH_MAX], real_cwd[PATH_MAX];
            if (snprintf(joined, sizeof(joined), "%s/%s", t.cwd, rel) < (int)sizeof(joined) &&
                realpath(t.cwd, real_cwd) && realpath(joined, real_target) &&
                strncmp(real_target, real_cwd, strlen(real_cwd)) == 0 &&
                real_target[strlen(real_cwd)] == '/' && unlink(real_target) == 0) {
                free(out); free(ebuf);
                csilk_json_t* r = csilk_json_object();
                csilk_json_add_bool(r, "ok", true);
                th_send_result(h, id_node, r);
                return;
            }
            free(out); free(ebuf);
            th_send_error(h, id_node, -32000, "failed to remove untracked file");
            return;
        }
        free(out); free(ebuf); out = ebuf = NULL;
        char* co_argv[] = {"git", "checkout", "--", (char*)rel, NULL};
        if (th_exec_argv(t.cwd, co_argv, NULL, 0, TH_EXEC_TIMEOUT_MS, 4096, &out, &ebuf, &ec, NULL, err, sizeof(err)) != 0 || ec != 0) {
            th_send_error(h, id_node, -32000, (ebuf && ebuf[0]) ? ebuf : (err[0] ? err : "git checkout failed"));
            free(out); free(ebuf); return;
        }
    } else if (unstage) {
        char* argv[] = {"git", "reset", "-q", "HEAD", "--", (char*)rel, NULL};
        if (th_exec_argv(t.cwd, argv, NULL, 0, TH_EXEC_TIMEOUT_MS, 4096, &out, &ebuf, &ec, NULL, err, sizeof(err)) != 0 || ec != 0) {
            th_send_error(h, id_node, -32000, (ebuf && ebuf[0]) ? ebuf : (err[0] ? err : "git reset failed"));
            free(out); free(ebuf); return;
        }
    } else {
        char* argv[] = {"git", "add", "--", (char*)rel, NULL};
        if (th_exec_argv(t.cwd, argv, NULL, 0, TH_EXEC_TIMEOUT_MS, 4096, &out, &ebuf, &ec, NULL, err, sizeof(err)) != 0 || ec != 0) {
            th_send_error(h, id_node, -32000, (ebuf && ebuf[0]) ? ebuf : (err[0] ? err : "git add failed"));
            free(out); free(ebuf); return;
        }
    }
    free(out); free(ebuf);
    csilk_json_t* r = csilk_json_object();
    csilk_json_add_bool(r, "ok", true);
    th_send_result(h, id_node, r);
}

static void
handle_thread_checkpoints_rpc(thread_host_t* h, const csilk_json_t* id_node, const char* method, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    if (!tid || !pico_cli_session_is_safe_id(tid)) {
        th_send_error(h, id_node, -32602, "valid threadId is required");
        return;
    }
    bool is_list = (strcmp(method, "thread/checkpoints") == 0);
    th_worker_t* w = th_worker_find_retain(h, tid);
    if (!w) {
        if (is_list) {
            csilk_json_t* res = csilk_json_object();
            csilk_json_add_string(res, "threadId", tid);
            csilk_json_add_bool(res, "workerActive", false);
            csilk_json_add_array(res, "checkpoints", csilk_json_array());
            csilk_json_add_int(res, "total", 0);
            th_send_result(h, id_node, res);
        } else {
            th_send_error(h, id_node, -32004, "no active worker checkpoints for this thread");
        }
        return;
    }
    if (!is_list) {
        pthread_mutex_lock(&w->state_lock);
        bool busy = (w->state != TH_WORKER_IDLE || w->turn_start_pending);
        pthread_mutex_unlock(&w->state_lock);
        if (busy) {
            th_worker_release(w);
            th_send_error(h, id_node, -32001, "cannot undo or rewind while a turn is active");
            return;
        }
    }
    const char* wmethod = is_list ? "session/checkpoints"
                                  : (strcmp(method, "thread/undo") == 0 ? "session/undo" : "session/rewind");
    csilk_json_t* wp = csilk_json_object();
    if (strcmp(method, "thread/rewind") == 0 && params) {
        if (csilk_json_get(params, "targetCount")) csilk_json_add_int(wp, "target_count", csilk_json_as_int64(csilk_json_get(params, "targetCount"), 0));
        else if (csilk_json_get(params, "target_count")) csilk_json_add_int(wp, "target_count", csilk_json_as_int64(csilk_json_get(params, "target_count"), 0));
        else if (csilk_json_get(params, "numTurns")) csilk_json_add_int(wp, "numTurns", csilk_json_as_int64(csilk_json_get(params, "numTurns"), 0));
    }
    csilk_json_t* wres = NULL;
    char werr[256] = {0};
    int ecode = -32000;
    int rc = th_worker_rpc(w, wmethod, wp, APP_HOST_WORKER_CTRL_TO_MS, &wres, &ecode, werr, sizeof(werr));
    th_worker_release(w);
    if (rc != 0 || !wres) {
        csilk_json_free(wres);
        th_send_error(h, id_node, ecode, werr[0] ? werr : "checkpoint rpc failed");
        return;
    }
    if (is_list) {
        csilk_json_add_string(wres, "threadId", tid);
        csilk_json_add_bool(wres, "workerActive", true);
        th_send_result(h, id_node, wres);
        return;
    }
    pthread_mutex_lock(&h->lock);
    th_invalidate_session_cache_locked(h, tid);
    pthread_mutex_unlock(&h->lock);
    csilk_json_t* patch = csilk_json_object();
    if (csilk_json_get(wres, "message_count")) {
        csilk_json_add_int(patch, "messageCount", csilk_json_as_int64(csilk_json_get(wres, "message_count"), 0));
    }
    th_emit_thread_updated(h, tid, patch);
    csilk_json_t* out = csilk_json_object();
    csilk_json_add_int(out, "restored", csilk_json_as_int64(csilk_json_get(wres, "restored"), 0));
    csilk_json_add_string(out, "summary", csilk_json_get_string(wres, "summary") ? csilk_json_get_string(wres, "summary") : "");
    csilk_json_add_int(out, "messageCount", csilk_json_as_int64(csilk_json_get(wres, "message_count"), 0));
    if (csilk_json_get(wres, "turn_count")) {
        csilk_json_add_int(out, "turnCount", csilk_json_as_int64(csilk_json_get(wres, "turn_count"), 0));
    }
    csilk_json_free(wres);
    th_send_result(h, id_node, out);
}

bool
th_dispatch_repo_request(thread_host_t* h, const csilk_json_t* id_node, const char* method, const csilk_json_t* params)
{
    if (strcmp(method, "workspace/git/diff") == 0) handle_git_diff(h, id_node, params);
    else if (strcmp(method, "workspace/git/stage") == 0) handle_git_stage_or_discard(h, id_node, params, false);
    else if (strcmp(method, "workspace/git/discard") == 0) handle_git_stage_or_discard(h, id_node, params, true);
    else if (strcmp(method, "workspace/worktree/list") == 0) th_handle_wt_list(h, id_node, params);
    else if (strcmp(method, "workspace/worktree/create") == 0) th_handle_wt_create(h, id_node, params);
    else if (strcmp(method, "workspace/worktree/diff") == 0) th_handle_wt_diff(h, id_node, params);
    else if (strcmp(method, "workspace/worktree/apply") == 0) th_handle_wt_apply(h, id_node, params);
    else if (strcmp(method, "workspace/worktree/merge") == 0) th_handle_wt_merge(h, id_node, params);
    else if (strcmp(method, "workspace/worktree/remove") == 0) th_handle_wt_remove(h, id_node, params);
    else if (strcmp(method, "workspace/worktree/clean") == 0) th_handle_wt_clean(h, id_node, params);
    else if (strcmp(method, "thread/handoff") == 0) th_handle_thread_handoff(h, id_node, params);
    else if (strcmp(method, "thread/checkpoints") == 0 || strcmp(method, "thread/undo") == 0 || strcmp(method, "thread/rewind") == 0)
        handle_thread_checkpoints_rpc(h, id_node, method, params);
    else if (strcmp(method, "workspace/terminal/start") == 0) th_handle_term_start(h, id_node, params);
    else if (strcmp(method, "workspace/terminal/write") == 0) th_handle_term_write(h, id_node, params);
    else if (strcmp(method, "workspace/terminal/poll") == 0) th_handle_term_poll(h, id_node, params);
    else if (strcmp(method, "workspace/terminal/resize") == 0) th_handle_term_resize(h, id_node, params);
    else if (strcmp(method, "workspace/terminal/terminate") == 0) th_handle_term_terminate(h, id_node, params);
    else if (strcmp(method, "workspace/terminal/list") == 0) th_handle_term_list(h, id_node, params);
    else if (strcmp(method, "workspace/pr/status") == 0) th_handle_pr_status(h, id_node, params);
    else if (strcmp(method, "workspace/pr/view") == 0) th_handle_pr_view(h, id_node, params);
    else if (strcmp(method, "workspace/pr/comment") == 0) th_handle_pr_comment(h, id_node, params);
    else if (strcmp(method, "workspace/pr/review") == 0) th_handle_pr_review(h, id_node, params);
    else if (strcmp(method, "workspace/pr/checkout") == 0) th_handle_pr_checkout(h, id_node, params);
    else return false;
    return true;
}

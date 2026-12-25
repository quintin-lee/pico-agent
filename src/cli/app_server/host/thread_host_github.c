#include "cli/app_server/host/thread_host_repo_priv.h"
#include "cli/session/coding_session.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static bool
parse_pr_num(const csilk_json_t* params, int* out_num, char* out_buf, size_t cap)
{
    int64_t n = params ? csilk_json_as_int64(csilk_json_get(params, "number"), 0) : 0;
    if (n <= 0 || n > 10000000) {
        return false;
    }
    *out_num = (int)n;
    snprintf(out_buf, cap, "%d", (int)n);
    return true;
}

static csilk_json_t*
parse_json_or_null(const char* s)
{
    if (!s || !s[0]) return NULL;
    csilk_json_t* doc = csilk_json_parse(s);
    if (!doc) return NULL;
    return doc;
}

void
th_handle_pr_status(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    char *out = NULL, *ebuf = NULL;
    int ec = -1;
    char* ver_argv[] = {"gh", "--version", NULL};
    if (th_exec_argv(t.cwd, ver_argv, NULL, 0, 5000, 4096, &out, &ebuf, &ec, NULL, err, sizeof(err)) != 0 || ec != 0) {
        free(out); free(ebuf);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "available", false);
        csilk_json_add_bool(res, "authenticated", false);
        csilk_json_add_string(res, "reason", "gh CLI not installed");
        csilk_json_add_null(res, "currentPr");
        csilk_json_add_array(res, "pullRequests", csilk_json_array());
        th_send_result(h, id_node, res);
        return;
    }
    free(out); free(ebuf); out = ebuf = NULL;

    char* auth_argv[] = {"gh", "auth", "status", NULL};
    if (th_exec_argv(t.cwd, auth_argv, NULL, 0, 8000, 4096, &out, &ebuf, &ec, NULL, err, sizeof(err)) != 0 || ec != 0) {
        free(out); free(ebuf);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "available", true);
        csilk_json_add_bool(res, "authenticated", false);
        csilk_json_add_string(res, "reason", "gh CLI not authenticated (run gh auth login)");
        csilk_json_add_null(res, "currentPr");
        csilk_json_add_array(res, "pullRequests", csilk_json_array());
        th_send_result(h, id_node, res);
        return;
    }
    free(out); free(ebuf); out = ebuf = NULL;

    csilk_json_t* cur_pr = NULL;
    char* cur_argv[] = {
        "gh", "pr", "view", "--json",
        "number,title,state,url,headRefName,baseRefName,author,isDraft,reviewDecision,additions,deletions,changedFiles",
        NULL
    };
    if (th_exec_argv(t.cwd, cur_argv, NULL, 0, TH_EXEC_TIMEOUT_MS, 65536, &out, &ebuf, &ec, NULL, NULL, 0) == 0 && ec == 0) {
        cur_pr = parse_json_or_null(out);
    }
    free(out); free(ebuf); out = ebuf = NULL;

    csilk_json_t* prs = NULL;
    char* list_argv[] = {
        "gh", "pr", "list", "--limit", "20", "--state", "open", "--json",
        "number,title,state,url,headRefName,baseRefName,author,isDraft,reviewDecision,additions,deletions,changedFiles",
        NULL
    };
    if (th_exec_argv(t.cwd, list_argv, NULL, 0, TH_EXEC_TIMEOUT_MS, 131072, &out, &ebuf, &ec, NULL, NULL, 0) == 0 && ec == 0) {
        prs = parse_json_or_null(out);
    }
    free(out); free(ebuf);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "available", true);
    csilk_json_add_bool(res, "authenticated", true);
    if (cur_pr && csilk_json_is_object(cur_pr)) csilk_json_add_object(res, "currentPr", cur_pr);
    else { csilk_json_free(cur_pr); csilk_json_add_null(res, "currentPr"); }
    if (prs && csilk_json_is_array(prs)) csilk_json_add_array(res, "pullRequests", prs);
    else { csilk_json_free(prs); csilk_json_add_array(res, "pullRequests", csilk_json_array()); }
    th_send_result(h, id_node, res);
}

void
th_handle_pr_view(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    int pr_num = 0;
    char num_s[24];
    if (!parse_pr_num(params, &pr_num, num_s, sizeof(num_s))) {
        th_send_error(h, id_node, -32602, "positive PR number is required");
        return;
    }
    char *out = NULL, *ebuf = NULL;
    int ec = -1;
    char* view_argv[] = {
        "gh", "pr", "view", num_s, "--json",
        "number,title,body,state,url,headRefName,baseRefName,author,isDraft,mergeable,reviewDecision,additions,deletions,changedFiles,files,reviews,comments",
        NULL
    };
    if (th_exec_argv(t.cwd, view_argv, NULL, 0, TH_EXEC_TIMEOUT_MS, TH_CMD_MAX_BYTES,
                     &out, &ebuf, &ec, NULL, err, sizeof(err)) != 0 || ec != 0) {
        th_send_error(h, id_node, -32000, (ebuf && ebuf[0]) ? ebuf : (err[0] ? err : "gh pr view failed"));
        free(out); free(ebuf);
        return;
    }
    csilk_json_t* pr = parse_json_or_null(out);
    free(out); free(ebuf); out = ebuf = NULL;
    if (!pr || !csilk_json_is_object(pr)) {
        csilk_json_free(pr);
        th_send_error(h, id_node, -32000, "invalid JSON from gh pr view");
        return;
    }
    char* diff = NULL;
    bool trunc = false;
    char* diff_argv[] = {"gh", "pr", "diff", num_s, NULL};
    if (th_exec_argv(t.cwd, diff_argv, NULL, 0, TH_EXEC_TIMEOUT_MS, TH_DIFF_MAX_BYTES,
                     &diff, &ebuf, &ec, &trunc, NULL, 0) != 0 || ec != 0) {
        free(diff); diff = NULL; trunc = false;
    }
    free(ebuf);
    th_sanitize_utf8_cap(&diff, TH_DIFF_MAX_BYTES, &trunc);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "pr", pr);
    csilk_json_add_string(res, "diff", diff ? diff : "");
    csilk_json_add_bool(res, "diffTruncated", trunc);
    free(diff);
    th_send_result(h, id_node, res);
}

void
th_handle_pr_comment(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    if (t.sandbox == AI_SANDBOX_READ_ONLY) {
        th_send_error(h, id_node, -32003, "PR comment disallowed in read-only sandbox");
        return;
    }
    int pr_num = 0;
    char num_s[24];
    const char* body = params ? csilk_json_get_string(params, "body") : NULL;
    if (!parse_pr_num(params, &pr_num, num_s, sizeof(num_s)) || !body || !body[0]) {
        th_send_error(h, id_node, -32602, "positive PR number and non-empty body are required");
        return;
    }
    char *out = NULL, *ebuf = NULL;
    int ec = -1;
    char* argv[] = {"gh", "pr", "comment", num_s, "--body-file", "-", NULL};
    if (th_exec_argv(t.cwd, argv, body, strlen(body), TH_EXEC_TIMEOUT_MS, 8192,
                     &out, &ebuf, &ec, NULL, err, sizeof(err)) != 0 || ec != 0) {
        th_send_error(h, id_node, -32000, (ebuf && ebuf[0]) ? ebuf : (err[0] ? err : "gh pr comment failed"));
        free(out); free(ebuf);
        return;
    }
    free(out); free(ebuf);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

void
th_handle_pr_review(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    if (t.sandbox == AI_SANDBOX_READ_ONLY) {
        th_send_error(h, id_node, -32003, "PR review disallowed in read-only sandbox");
        return;
    }
    int pr_num = 0;
    char num_s[24];
    const char* event = params ? csilk_json_get_string(params, "event") : NULL;
    const char* body = params ? csilk_json_get_string(params, "body") : NULL;
    if (!parse_pr_num(params, &pr_num, num_s, sizeof(num_s)) || !event || !event[0]) {
        th_send_error(h, id_node, -32602, "positive PR number and event are required");
        return;
    }
    const char* flag = NULL;
    bool need_body = false;
    if (strcmp(event, "approve") == 0) { flag = "--approve"; }
    else if (strcmp(event, "comment") == 0) { flag = "--comment"; need_body = true; }
    else if (strcmp(event, "request-changes") == 0) { flag = "--request-changes"; need_body = true; }
    else {
        th_send_error(h, id_node, -32602, "event must be approve, comment, or request-changes");
        return;
    }
    if (need_body && (!body || !body[0])) {
        th_send_error(h, id_node, -32602, "non-empty body is required for this review event");
        return;
    }
    char *out = NULL, *ebuf = NULL;
    int ec = -1;
    bool send_body = (body && body[0]);
    char* argv_b[] = {"gh", "pr", "review", num_s, (char*)flag, "--body-file", "-", NULL};
    char* argv_nb[] = {"gh", "pr", "review", num_s, (char*)flag, NULL};
    if (th_exec_argv(t.cwd, send_body ? argv_b : argv_nb,
                     send_body ? body : NULL, send_body ? strlen(body) : 0,
                     TH_EXEC_TIMEOUT_MS, 8192, &out, &ebuf, &ec, NULL, err, sizeof(err)) != 0 || ec != 0) {
        th_send_error(h, id_node, -32000, (ebuf && ebuf[0]) ? ebuf : (err[0] ? err : "gh pr review failed"));
        free(out); free(ebuf);
        return;
    }
    free(out); free(ebuf);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

void
th_handle_pr_checkout(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    if (t.sandbox == AI_SANDBOX_READ_ONLY) {
        th_send_error(h, id_node, -32003, "PR checkout disallowed in read-only sandbox");
        return;
    }
    int pr_num = 0;
    char num_s[24];
    if (!parse_pr_num(params, &pr_num, num_s, sizeof(num_s))) {
        th_send_error(h, id_node, -32602, "positive PR number is required");
        return;
    }
    bool in_wt = params ? csilk_json_as_bool(csilk_json_get(params, "inWorktree"), true) : true;
    bool create_thread = params ? csilk_json_as_bool(csilk_json_get(params, "createThread"), true) : true;

    char *out = NULL, *ebuf = NULL;
    int ec = -1;
    if (!in_wt) {
        char* argv[] = {"gh", "pr", "checkout", num_s, NULL};
        if (th_exec_argv(t.cwd, argv, NULL, 0, TH_EXEC_TIMEOUT_MS, 8192,
                         &out, &ebuf, &ec, NULL, err, sizeof(err)) != 0 || ec != 0) {
            th_send_error(h, id_node, -32000, (ebuf && ebuf[0]) ? ebuf : (err[0] ? err : "gh pr checkout failed"));
            free(out); free(ebuf);
            return;
        }
        free(out); free(ebuf);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        csilk_json_add_bool(res, "inWorktree", false);
        th_send_result(h, id_node, res);
        return;
    }

    char refspec[96];
    char pr_branch[64];
    char wt_name[48];
    snprintf(refspec, sizeof(refspec), "+pull/%d/head:refs/heads/pico/pr/%d", pr_num, pr_num);
    snprintf(pr_branch, sizeof(pr_branch), "pico/pr/%d", pr_num);
    snprintf(wt_name, sizeof(wt_name), "pr-%d", pr_num);
    char* fetch_argv[] = {"git", "fetch", "origin", refspec, NULL};
    if (th_exec_argv(t.proj_path, fetch_argv, NULL, 0, TH_EXEC_TIMEOUT_MS, 8192,
                     &out, &ebuf, &ec, NULL, err, sizeof(err)) != 0 || ec != 0) {
        th_send_error(h, id_node, -32000, (ebuf && ebuf[0]) ? ebuf : (err[0] ? err : "git fetch PR failed"));
        free(out); free(ebuf);
        return;
    }
    free(out); free(ebuf);

    coding_worktree_info_t wt;
    if (coding_worktree_create(t.proj_path, wt_name, pr_branch, &wt, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32000, err[0] ? err : "worktree create for PR failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "inWorktree", true);
    csilk_json_add_object(res, "worktree", th_worktree_to_json(&wt));

    if (create_thread) {
        pico_cli_session_meta_t meta;
        memset(&meta, 0, sizeof(meta));
        pico_cli_session_generate_id(meta.id, sizeof(meta.id));
        snprintf(meta.title, sizeof(meta.title), "PR #%d", pr_num);
        snprintf(meta.workspace_root, sizeof(meta.workspace_root), "%s", wt.path);
        snprintf(meta.git_branch, sizeof(meta.git_branch), "%.*s", (int)(sizeof(meta.git_branch) - 1), wt.branch);
        snprintf(meta.git_commit, sizeof(meta.git_commit), "%s", wt.head_commit);
        meta.sandbox = t.sandbox;
        meta.approval = t.approval;
        meta.created_at = (int64_t)time(NULL);
        meta.updated_at = meta.created_at;
        csilk_json_t* empty = csilk_json_array();
        if (pico_cli_session_save(&meta, empty) == 0) {
            pthread_mutex_lock(&h->lock);
            th_entry_t* e = th_upsert_entry_locked(h, meta.id);
            if (e) {
                e->has_sandbox = true; e->sandbox = t.sandbox;
                e->has_approval = true; e->approval = t.approval;
                (void)th_catalog_save_entries(h);
            }
            th_refresh_session_cache_locked(h, false);
            th_session_cache_t sc;
            memset(&sc, 0, sizeof(sc));
            snprintf(sc.thread_id, sizeof(sc.thread_id), "%s", meta.id);
            snprintf(sc.title, sizeof(sc.title), "%s", meta.title);
            snprintf(sc.workspace_root, sizeof(sc.workspace_root), "%s", wt.path);
            snprintf(sc.git_branch, sizeof(sc.git_branch), "%.*s", (int)(sizeof(sc.git_branch) - 1), wt.branch);
            snprintf(sc.git_commit, sizeof(sc.git_commit), "%s", wt.head_commit);
            sc.created_at = meta.created_at;
            sc.updated_at = meta.updated_at;
            csilk_json_t* tj = th_build_thread_json(h, &sc, e, t.proj_id, "idle");
            pthread_mutex_unlock(&h->lock);
            csilk_json_t* notif = csilk_json_object();
            csilk_json_add_object(notif, "thread", csilk_json_copy(tj));
            th_send_notification(h, "thread/started", notif);
            csilk_json_add_object(res, "thread", tj);
        }
        csilk_json_free(empty);
    }
    th_send_result(h, id_node, res);
}

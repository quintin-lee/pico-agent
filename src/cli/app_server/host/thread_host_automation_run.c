#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/host/thread_host_automations_internal.h"
#include "cli/session/coding_session.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/worktree/coding_worktree.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
th_auto_set_run_status(thread_host_t* h, const char* run_id, const char* status,
                       const char* error, const char* summary)
{
    pthread_mutex_lock(&h->lock);
    for (size_t i = 0; i < h->run_count; i++) {
        if (strcmp(h->runs[i].id, run_id) != 0) {
            continue;
        }
        th_run_t* r = &h->runs[i];
        th_auto_str_copy(r->status, sizeof(r->status), status);
        if (error && error[0]) {
            th_auto_str_copy(r->error, sizeof(r->error), error);
        }
        if (summary) {
            th_auto_str_copy(r->summary, sizeof(r->summary), summary);
        }
        r->finished_ms = th_automation_now_ms();
        (void)th_automation_catalog_save_runs(h);
        break;
    }
    th_auto_save_automations_locked(h);
    pthread_mutex_unlock(&h->lock);
}

static void
th_auto_emit_run(thread_host_t* h, const th_run_t* run, const char* status)
{
    (void)status;
    th_run_t snap = *run;
    pthread_mutex_lock(&h->lock);
    for (size_t i = 0; i < h->run_count; i++) {
        if (strcmp(h->runs[i].id, run->id) == 0) {
            snap = h->runs[i];
            break;
        }
    }
    pthread_mutex_unlock(&h->lock);
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_object(p, "run", th_auto_run_to_json(&snap));
    th_send_notification(h, "workspace/automation/runUpdated", p);
}

static void
th_auto_fail_run(thread_host_t* h, const th_run_t* run, const char* error)
{
    th_auto_set_run_status(h, run->id, "failed", error, NULL);
    th_auto_emit_run(h, run, "failed");
}

static char*
th_auto_build_prompt(const th_automation_t* a, const th_template_t* tpl)
{
    size_t cap = 4096;
    char* prompt = (char*)calloc(1, cap);
    if (!prompt) {
        return NULL;
    }
    if (tpl && tpl->system_prompt[0]) {
        snprintf(prompt, cap, "%.2000s\n", tpl->system_prompt);
    } else if (tpl && tpl->first_prompt[0] && !a->prompt[0]) {
        snprintf(prompt, cap, "%.2000s", tpl->first_prompt);
    }
    if (a->prompt[0]) {
        size_t used = strlen(prompt);
        if (used && prompt[used - 1] != '\n') {
            snprintf(prompt + used, cap - used, "\n");
        }
        used = strlen(prompt);
        snprintf(prompt + used, cap - used, "%s", a->prompt);
    }
    if (a->skills[0]) {
        /* Append $skill-name mentions so the runtime expands them. */
        char* cur = strdup(a->skills);
        if (cur) {
            size_t used = strlen(prompt);
            if (used && prompt[used - 1] != '\n') {
                snprintf(prompt + used, cap - used, "\n");
            }
            char* save = NULL;
            for (char* tok = strtok_r(cur, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
                while (*tok == ' ') tok++;
                if (!*tok) continue;
                size_t used2 = strlen(prompt);
                snprintf(prompt + used2, cap - used2, "$%s ", tok);
            }
            free(cur);
        }
    }
    return prompt;
}

static const th_template_t*
th_auto_find_template_locked(const thread_host_t* h, const char* id);

int
th_auto_create_thread(thread_host_t* h, const th_thread_create_req_t* req,
                      char* out_thread_id, size_t id_cap,
                      char* out_wt_name, size_t wt_cap, bool* out_used_wt,
                      char* err, size_t err_cap)
{
    if (out_thread_id && id_cap) out_thread_id[0] = '\0';
    if (out_wt_name && wt_cap) out_wt_name[0] = '\0';
    if (out_used_wt) *out_used_wt = false;
    if (!req->project_path || !req->project_path[0] || access(req->project_path, F_OK) != 0) {
        snprintf(err, err_cap, "project path missing");
        return -1;
    }
    char session_cwd[PATH_MAX];
    snprintf(session_cwd, sizeof(session_cwd), "%s", req->project_path);
    coding_worktree_info_t wt_info;
    memset(&wt_info, 0, sizeof(wt_info));
    bool used_wt = false;
    if (req->wt_mode && strcmp(req->wt_mode, "dedicated") == 0) {
        if (req->eff_sb == AI_SANDBOX_READ_ONLY) {
            snprintf(err, err_cap, "worktree creation disallowed in read-only sandbox");
            return -2;
        }
        char name[128];
        if (req->wt_name && req->wt_name[0]) {
            snprintf(name, sizeof(name), "%s", req->wt_name);
        } else {
            snprintf(name, sizeof(name), "automation-%.12s-%.16lld", req->wt_fallback ? req->wt_fallback : "run",
                     (long long)th_automation_now_ms());
        }
        char wt_err[256] = {0};
        if (coding_worktree_create(req->project_path, name, NULL, &wt_info, wt_err, sizeof(wt_err)) != 0) {
            snprintf(err, err_cap, "%s", wt_err[0] ? wt_err : "failed to create worktree");
            return -1;
        }
        snprintf(session_cwd, sizeof(session_cwd), "%s", wt_info.path);
        used_wt = true;
    }
    pico_cli_session_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    pico_cli_session_generate_id(meta.id, sizeof(meta.id));
    snprintf(meta.title, sizeof(meta.title), "%.120s", req->title && req->title[0] ? req->title : "Automation run");
    snprintf(meta.workspace_root, sizeof(meta.workspace_root), "%s", session_cwd);
    if (used_wt) {
        snprintf(meta.git_branch, sizeof(meta.git_branch), "%.127s", wt_info.branch);
        snprintf(meta.git_commit, sizeof(meta.git_commit), "%s", wt_info.head_commit);
    }
    if (req->model && req->model[0]) snprintf(meta.model, sizeof(meta.model), "%s", req->model);
    meta.sandbox = req->eff_sb;
    meta.approval = req->eff_ap;
    meta.created_at = (int64_t)time(NULL);
    meta.updated_at = meta.created_at;
    csilk_json_t* empty_hist = csilk_json_array();
    int src = pico_cli_session_save(&meta, empty_hist);
    csilk_json_free(empty_hist);
    if (src != 0) {
        if (used_wt) {
            (void)coding_worktree_remove(req->project_path, wt_info.name, true, false, NULL, 0);
        }
        snprintf(err, err_cap, "failed to persist session");
        return -1;
    }
    const char* proj_id = "";
    pthread_mutex_lock(&h->lock);
    th_entry_t* e = th_upsert_entry_locked(h, meta.id);
    if (e) {
        e->has_sandbox = true;
        e->sandbox = req->eff_sb;
        e->has_approval = true;
        e->approval = req->eff_ap;
        (void)th_catalog_save_entries(h);
    }
    th_project_t* p = th_find_project_for_cwd_locked(h, req->project_path);
    if (!p) {
        p = th_ensure_project_locked(h, req->project_path, NULL, NULL);
    }
    if (p) {
        proj_id = p->id;
    }
    th_refresh_session_cache_locked(h, false);
    th_session_cache_t sc_copy;
    memset(&sc_copy, 0, sizeof(sc_copy));
    snprintf(sc_copy.thread_id, sizeof(sc_copy.thread_id), "%s", meta.id);
    snprintf(sc_copy.title, sizeof(sc_copy.title), "%s", meta.title);
    snprintf(sc_copy.workspace_root, sizeof(sc_copy.workspace_root), "%s", meta.workspace_root);
    sc_copy.created_at = meta.created_at;
    sc_copy.updated_at = meta.updated_at;
    for (size_t i = 0; i < h->cache_count; i++) {
        if (strcmp(h->cache[i].thread_id, meta.id) == 0) {
            sc_copy = h->cache[i];
            break;
        }
    }
    csilk_json_t* tj = th_build_thread_json(h, &sc_copy, e, proj_id, "idle");
    pthread_mutex_unlock(&h->lock);
    csilk_json_t* notif = csilk_json_object();
    csilk_json_add_object(notif, "thread", tj);
    th_send_notification(h, "thread/started", notif);

    if (out_thread_id && id_cap) th_auto_str_copy(out_thread_id, id_cap, meta.id);
    if (out_used_wt) *out_used_wt = used_wt;
    if (out_wt_name && wt_cap) {
        th_auto_str_copy(out_wt_name, wt_cap, used_wt ? wt_info.name : "");
    }
    return 0;
}

int
th_auto_start_turn(thread_host_t* h, const char* thread_id, const char* cwd,
                   const char* project_path, const char* prompt, char* err, size_t err_cap)
{
    if (!prompt || !prompt[0]) {
        snprintf(err, err_cap, "empty prompt");
        return -1;
    }
    char* expanded = coding_skills_expand_dollar_mentions(project_path, prompt, NULL, 0);
    char* final_prompt = expanded ? expanded : strdup(prompt);
    if (!final_prompt) {
        snprintf(err, err_cap, "out of memory");
        return -1;
    }
    th_worker_t* w = NULL;
    char werr[256] = {0};
    if (th_worker_ensure(h, thread_id, cwd, &w, werr, sizeof(werr)) != 0) {
        free(final_prompt);
        snprintf(err, err_cap, "%s", werr[0] ? werr : "failed to start worker");
        return -1;
    }
    pthread_mutex_lock(&w->state_lock);
    if (w->state != TH_WORKER_IDLE || w->turn_start_pending) {
        pthread_mutex_unlock(&w->state_lock);
        th_worker_release(w);
        free(final_prompt);
        snprintf(err, err_cap, "worker busy");
        return -1;
    }
    char turn_id[64];
    snprintf(turn_id, sizeof(turn_id), "turn_%lld_auto", (long long)time(NULL));
    w->state = TH_WORKER_RUNNING;
    w->turn_start_pending = true;
    w->turn_had_error = false;
    w->last_turn_error = false;
    th_auto_str_copy(w->active_turn_id, sizeof(w->active_turn_id), turn_id);
    w->last_active_ms = th_automation_now_ms();
    pthread_mutex_unlock(&w->state_lock);
    csilk_json_t* wp = csilk_json_object();
    csilk_json_add_string(wp, "session_id", thread_id);
    csilk_json_add_string(wp, "prompt", final_prompt);
    free(final_prompt);
    csilk_json_t* wres = NULL;
    int werr_code = -32000;
    int wrc = th_worker_rpc(w, "turn/start", wp, APP_HOST_WORKER_CTRL_TO_MS,
                            &wres, &werr_code, werr, sizeof(werr));
    csilk_json_free(wres);
    if (wrc != 0) {
        th_worker_flush_buffered_notifs(w, false);
        pthread_mutex_lock(&w->state_lock);
        w->state = TH_WORKER_IDLE;
        w->active_turn_id[0] = '\0';
        w->turn_start_pending = false;
        pthread_mutex_unlock(&w->state_lock);
        th_worker_release(w);
        snprintf(err, err_cap, "%s", werr[0] ? werr : "worker rejected turn/start");
        return -1;
    }
    csilk_json_t* patch = csilk_json_object();
    csilk_json_add_string(patch, "runtime", "running");
    th_emit_thread_updated(h, thread_id, patch);
    th_worker_flush_buffered_notifs(w, true);
    th_worker_release(w);
    return 0;
}

static const th_template_t*
th_auto_find_template_locked(const thread_host_t* h, const char* id)
{
    for (size_t i = 0; i < h->template_count; i++) {
        if (strcmp(h->templates[i].id, id) == 0) {
            return &h->templates[i];
        }
    }
    return NULL;
}

void
th_auto_run_execute(thread_host_t* h, const th_run_t* run)
{
    th_automation_t a;
    memset(&a, 0, sizeof(a));
    pthread_mutex_lock(&h->lock);
    for (size_t i = 0; i < h->automation_count; i++) {
        if (strcmp(h->automations[i].id, run->automation_id) == 0) {
            a = h->automations[i];
            break;
        }
    }
    th_template_t tpl;
    memset(&tpl, 0, sizeof(tpl));
    bool have_tpl = false;
    const th_template_t* found_tpl = th_auto_find_template_locked(h, a.thread_template_id);
    if (found_tpl) {
        tpl = *found_tpl;
        have_tpl = true;
    }
    pthread_mutex_unlock(&h->lock);

    if (!a.project_path[0] || access(a.project_path, F_OK) != 0) {
        th_auto_fail_run(h, run, "project path missing");
        return;
    }
    ai_sandbox_mode_t eff_sb = AI_SANDBOX_WORKSPACE_WRITE;
    ai_approval_policy_t eff_ap = AI_APPROVAL_ON_REQUEST;
    bool clamped = false;
    th_resolve_effective_policy(h, a.project_path, false, eff_sb, false, eff_ap,
                                &eff_sb, &eff_ap, &clamped, NULL, 0);
    th_thread_create_req_t req;
    memset(&req, 0, sizeof(req));
    req.project_path = a.project_path;
    req.title = a.name[0] ? a.name : "Automation run";
    req.wt_mode = a.worktree_mode;
    req.wt_name = a.worktree_name;
    req.wt_fallback = run->id;
    req.model = a.model;
    req.eff_sb = eff_sb;
    req.eff_ap = eff_ap;
    char thread_id[64] = {0};
    char wt_name[64] = {0};
    bool used_wt = false;
    char cerr[256] = {0};
    int crc = th_auto_create_thread(h, &req, thread_id, sizeof(thread_id),
                                    wt_name, sizeof(wt_name), &used_wt, cerr, sizeof(cerr));
    if (crc != 0) {
        th_auto_fail_run(h, run, cerr[0] ? cerr : "failed to create thread");
        return;
    }
    /* Resolve the thread cwd before starting the turn. */
    char session_cwd[PATH_MAX];
    snprintf(session_cwd, sizeof(session_cwd), "%s", a.project_path);
    pthread_mutex_lock(&h->lock);
    for (size_t i = 0; i < h->cache_count; i++) {
        if (strcmp(h->cache[i].thread_id, thread_id) == 0) {
            snprintf(session_cwd, sizeof(session_cwd), "%s", h->cache[i].workspace_root);
            break;
        }
    }
    pthread_mutex_unlock(&h->lock);

    /* Record tile mapping + mark running before starting the turn. */
    pthread_mutex_lock(&h->lock);
    for (size_t i = 0; i < h->run_count; i++) {
        if (strcmp(h->runs[i].id, run->id) == 0) {
            th_auto_str_copy(h->runs[i].thread_id, sizeof(h->runs[i].thread_id), thread_id);
            if (used_wt) {
                th_auto_str_copy(h->runs[i].worktree_name, sizeof(h->runs[i].worktree_name), wt_name);
            }
            th_auto_str_copy(h->runs[i].status, sizeof(h->runs[i].status), "running");
            h->runs[i].finished_ms = 0;
            break;
        }
    }
    (void)th_automation_catalog_save_runs(h);
    th_run_t running_snap;
    memset(&running_snap, 0, sizeof(running_snap));
    th_auto_str_copy(running_snap.id, sizeof(running_snap.id), run->id);
    running_snap = *run;
    th_auto_str_copy(running_snap.status, sizeof(running_snap.status), "running");
    th_auto_str_copy(running_snap.thread_id, sizeof(running_snap.thread_id), thread_id);
    if (h->auto_run_count >= 64) {
        memmove(&h->auto_runs[0], &h->auto_runs[1], 63 * sizeof(th_auto_run_ctx_t));
        h->auto_run_count = 63;
    }
    th_auto_run_ctx_t* ctx = &h->auto_runs[h->auto_run_count++];
    memset(ctx, 0, sizeof(*ctx));
    th_auto_str_copy(ctx->run_id, sizeof(ctx->run_id), run->id);
    th_auto_str_copy(ctx->automation_id, sizeof(ctx->automation_id), a.id);
    th_auto_str_copy(ctx->thread_id, sizeof(ctx->thread_id), thread_id);
    if (used_wt) {
        th_auto_str_copy(ctx->worktree_name, sizeof(ctx->worktree_name), wt_name);
    }
    ctx->auto_cleanup = a.worktree_auto_cleanup;
    pthread_mutex_unlock(&h->lock);
    th_auto_emit_run(h, &running_snap, "running");

    char* prompt = th_auto_build_prompt(&a, have_tpl ? &tpl : NULL);
    if (!prompt || !prompt[0]) {
        free(prompt);
        th_auto_fail_run(h, run, "automation has no prompt");
        return;
    }
    char terr[256] = {0};
    int trc = th_auto_start_turn(h, thread_id, session_cwd, used_wt ? session_cwd : a.project_path,
                                 prompt, terr, sizeof(terr));
    free(prompt);
    if (trc != 0) {
        th_auto_fail_run(h, run, terr[0] ? terr : "failed to start turn");
        return;
    }
}

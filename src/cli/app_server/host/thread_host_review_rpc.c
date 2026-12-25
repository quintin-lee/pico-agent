#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/host/thread_host_automations_internal.h"
#include "cli/session/coding_session.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void
th_auto_handle_review_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* status = csilk_json_get_string(params, "status");
    pthread_mutex_lock(&h->lock);
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < h->review_count; i++) {
        if (status && status[0] && strcmp(h->reviews[i].status, status) != 0) {
            continue;
        }
        csilk_json_array_append(arr, th_auto_review_to_json(&h->reviews[i]));
    }
    pthread_mutex_unlock(&h->lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "items", arr);
    th_send_result(h, id_node, res);
}

void
th_auto_handle_review_resolve(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* id = csilk_json_get_string(params, "id");
    const char* action = csilk_json_get_string(params, "action");
    if (!id || !id[0] || !action || !action[0]) {
        th_send_error(h, id_node, -32602, "id and action are required");
        return;
    }
    const char* new_status = NULL;
    if (strcmp(action, "approve") == 0) new_status = "approved";
    else if (strcmp(action, "reject") == 0) new_status = "rejected";
    else if (strcmp(action, "skip") == 0) new_status = "skipped";
    if (!new_status) {
        th_send_error(h, id_node, -32602, "action must be approve, reject or skip");
        return;
    }
    pthread_mutex_lock(&h->lock);
    th_review_t* v = NULL;
    for (size_t i = 0; i < h->review_count; i++) {
        if (strcmp(h->reviews[i].id, id) == 0) {
            v = &h->reviews[i];
            break;
        }
    }
    if (!v) {
        pthread_mutex_unlock(&h->lock);
        th_send_error(h, id_node, -32004, "review item not found");
        return;
    }
    if (strcmp(v->status, "pending") != 0) {
        pthread_mutex_unlock(&h->lock);
        th_send_error(h, id_node, -32602, "review item already resolved");
        return;
    }
    bool approving = strcmp(new_status, "approved") == 0;
    char cwd[PATH_MAX] = {0};
    char prompt[2200] = {0};
    if (approving) {
        /* Validate everything the approve path needs before mutating status so
         * a failed approve leaves the item pending (re-resolvable). */
        if (!v->thread_id[0]) {
            pthread_mutex_unlock(&h->lock);
            th_send_error(h, id_node, -32000, "review item has no thread");
            return;
        }
        bool found = false;
        for (size_t i = 0; i < h->cache_count; i++) {
            if (strcmp(h->cache[i].thread_id, v->thread_id) == 0) {
                snprintf(cwd, sizeof(cwd), "%s", h->cache[i].workspace_root);
                found = true;
                break;
            }
        }
        if (!found || !cwd[0]) {
            pthread_mutex_unlock(&h->lock);
            th_send_error(h, id_node, -32000, "review thread not found");
            return;
        }
        snprintf(prompt, sizeof(prompt), "%.2000s", v->content);
        if (!prompt[0]) {
            pthread_mutex_unlock(&h->lock);
            th_send_error(h, id_node, -32000, "review item has no content");
            return;
        }
    }
    th_auto_str_copy(v->status, sizeof(v->status), new_status);
    v->resolved_ms = th_automation_now_ms();
    th_review_t snap = *v;
    th_auto_save_reviews_locked(h);
    pthread_mutex_unlock(&h->lock);

    char err[256] = {0};
    if (approving &&
        th_auto_start_turn(h, snap.thread_id, cwd, cwd, prompt, err, sizeof(err)) != 0) {
        /* Roll back the transition so the item stays actionable. */
        pthread_mutex_lock(&h->lock);
        for (size_t i = 0; i < h->review_count; i++) {
            if (strcmp(h->reviews[i].id, id) == 0) {
                th_auto_str_copy(h->reviews[i].status, sizeof(h->reviews[i].status), "pending");
                h->reviews[i].resolved_ms = 0;
                (void)th_auto_save_reviews_locked(h);
                break;
            }
        }
        pthread_mutex_unlock(&h->lock);
        th_send_error(h, id_node, -32000, err[0] ? err : "thread start failed");
        return;
    }
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_object(p, "item", th_auto_review_to_json(&snap));
    th_send_notification(h, "workspace/review/updated", p);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "item", th_auto_review_to_json(&snap));
    th_send_result(h, id_node, res);
}

void
th_auto_handle_template_list(thread_host_t* h, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&h->lock);
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < h->template_count; i++) {
        csilk_json_array_append(arr, th_auto_template_to_json(&h->templates[i]));
    }
    pthread_mutex_unlock(&h->lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "templates", arr);
    th_send_result(h, id_node, res);
}

void
th_auto_handle_template_save(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = csilk_json_get_string(params, "name");
    const char* project_path = csilk_json_get_string(params, "projectPath");
    if (!name || !name[0]) {
        th_send_error(h, id_node, -32602, "name is required");
        return;
    }
    if (!project_path || !project_path[0]) {
        th_send_error(h, id_node, -32602, "projectPath is required");
        return;
    }
    char canon[PATH_MAX];
    if (!realpath(project_path, canon)) {
        th_send_error(h, id_node, -32602, "projectPath does not exist");
        return;
    }
    const char* id = csilk_json_get_string(params, "id");
    pthread_mutex_lock(&h->lock);
    th_template_t* slot = NULL;
    if (id && id[0]) {
        for (size_t i = 0; i < h->template_count; i++) {
            if (strcmp(h->templates[i].id, id) == 0) {
                slot = &h->templates[i];
                break;
            }
        }
    }
    if (!slot) {
        if (h->template_count >= APP_HOST_MAX_TEMPLATES) {
            pthread_mutex_unlock(&h->lock);
            th_send_error(h, id_node, -32000, "too many templates");
            return;
        }
        slot = &h->templates[h->template_count++];
        memset(slot, 0, sizeof(*slot));
        th_auto_gen_id("tpl", slot->id, sizeof(slot->id));
    }
    th_auto_str_copy(slot->name, sizeof(slot->name), name);
    th_auto_str_copy(slot->project_path, sizeof(slot->project_path), canon);
    const char* sp = csilk_json_get_string(params, "systemPrompt");
    const char* fp = csilk_json_get_string(params, "firstPrompt");
    if (sp) th_auto_str_copy(slot->system_prompt, sizeof(slot->system_prompt), sp);
    if (fp) th_auto_str_copy(slot->first_prompt, sizeof(slot->first_prompt), fp);
    const csilk_json_t* wt = csilk_json_get(params, "worktree");
    const char* wtm = wt ? csilk_json_get_string(wt, "mode") : csilk_json_get_string(params, "worktreeMode");
    const char* wtn = wt ? csilk_json_get_string(wt, "name") : NULL;
    if (wtm && wtm[0] && strcmp(wtm, "project") != 0 && strcmp(wtm, "dedicated") != 0) {
        pthread_mutex_unlock(&h->lock);
        th_send_error(h, id_node, -32602, "invalid worktree mode");
        return;
    }
    th_auto_str_copy(slot->worktree_mode, sizeof(slot->worktree_mode), (wtm && wtm[0]) ? wtm : "project");
    th_auto_str_copy(slot->worktree_name, sizeof(slot->worktree_name), wtn ? wtn : "");
    const char* model = csilk_json_get_string(params, "model");
    if (model) th_auto_str_copy(slot->model, sizeof(slot->model), model);
    slot->created_at_ms = th_automation_now_ms();
    th_template_t snap = *slot;
    th_auto_save_templates_locked(h);
    pthread_mutex_unlock(&h->lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "template", th_auto_template_to_json(&snap));
    th_send_result(h, id_node, res);
}

void
th_auto_handle_template_fork(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* id = csilk_json_get_string(params, "id");
    if (!id || !id[0]) {
        th_send_error(h, id_node, -32602, "valid id is required");
        return;
    }
    pthread_mutex_lock(&h->lock);
    const th_template_t* t = NULL;
    for (size_t i = 0; i < h->template_count; i++) {
        if (strcmp(h->templates[i].id, id) == 0) {
            t = &h->templates[i];
            break;
        }
    }
    th_template_t snap;
    memset(&snap, 0, sizeof(snap));
    if (t) snap = *t;
    pthread_mutex_unlock(&h->lock);
    if (!t) {
        th_send_error(h, id_node, -32004, "thread template not found");
        return;
    }
    const char* req_pp = csilk_json_get_string(params, "projectPath");
    char canon[PATH_MAX];
    struct stat st;
    const char* pp = (req_pp && req_pp[0]) ? req_pp : snap.project_path;
    if (!pp || !realpath(pp, canon) || stat(canon, &st) != 0 || !S_ISDIR(st.st_mode)) {
        th_send_error(h, id_node, -32602, "projectPath does not exist");
        return;
    }
    ai_sandbox_mode_t eff_sb = AI_SANDBOX_WORKSPACE_WRITE;
    ai_approval_policy_t eff_ap = AI_APPROVAL_ON_REQUEST;
    bool clamped = false;
    th_resolve_effective_policy(h, canon, false, eff_sb, false, eff_ap,
                                &eff_sb, &eff_ap, &clamped, NULL, 0);
    th_thread_create_req_t req;
    memset(&req, 0, sizeof(req));
    req.project_path = canon;
    req.title = snap.name[0] ? snap.name : "Thread template";
    req.wt_mode = snap.worktree_mode[0] ? snap.worktree_mode : "project";
    req.wt_name = snap.worktree_name;
    req.wt_fallback = snap.id;
    req.model = snap.model;
    req.eff_sb = eff_sb;
    req.eff_ap = eff_ap;
    char thread_id[64] = {0};
    char wt_name[64] = {0};
    bool used_wt = false;
    char cerr[256] = {0};
    int crc = th_auto_create_thread(h, &req, thread_id, sizeof(thread_id),
                                    wt_name, sizeof(wt_name), &used_wt, cerr, sizeof(cerr));
    if (crc != 0) {
        int code = crc == -2 ? -32003 : -32000;
        th_send_error(h, id_node, code, cerr[0] ? cerr : "thread start failed");
        return;
    }
    char cwd[PATH_MAX];
    snprintf(cwd, sizeof(cwd), "%s", canon);
    pthread_mutex_lock(&h->lock);
    for (size_t i = 0; i < h->cache_count; i++) {
        if (strcmp(h->cache[i].thread_id, thread_id) == 0) {
            snprintf(cwd, sizeof(cwd), "%s", h->cache[i].workspace_root);
            break;
        }
    }
    pthread_mutex_unlock(&h->lock);

    char prompt[4200];
    prompt[0] = '\0';
    size_t used = 0;
    if (snap.system_prompt[0]) {
        snprintf(prompt, sizeof(prompt), "%.2000s", snap.system_prompt);
        used = strlen(prompt);
        if (used && prompt[used - 1] != '\n' && used + 1 < sizeof(prompt)) {
            prompt[used++] = '\n';
            prompt[used] = '\0';
        }
    }
    if (snap.first_prompt[0] && used + 1 < sizeof(prompt)) {
        snprintf(prompt + used, sizeof(prompt) - used, "%.2000s", snap.first_prompt);
    }
    if (!prompt[0]) {
        snprintf(prompt, sizeof(prompt), "Continue the thread.");
    }
    char terr[256] = {0};
    if (th_auto_start_turn(h, thread_id, cwd, used_wt ? cwd : canon, prompt, terr, sizeof(terr)) != 0) {
        th_send_error(h, id_node, -32000, terr[0] ? terr : "thread start failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "threadId", thread_id);
    th_send_result(h, id_node, res);
}

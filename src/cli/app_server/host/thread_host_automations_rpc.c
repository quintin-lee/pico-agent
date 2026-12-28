#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/host/thread_host_automations_internal.h"
#include "cli/session/coding_session.h"
#include "services/ai/coding/context/coding_skills.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Declared in thread_host_automation_cron.c */
bool th_schedule_expr_valid(const char* kind, const char* expr, const char* tz);

static bool
auto_is_valid_id(const char* id)
{
    if (!id || !id[0] || strlen(id) > 60) {
        return false;
    }
    for (const char* p = id; *p; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '-')) {
            return false;
        }
    }
    return true;
}

static const th_automation_t*
auto_find_locked(const thread_host_t* h, const char* id)
{
    for (size_t i = 0; i < h->automation_count; i++) {
        if (strcmp(h->automations[i].id, id) == 0) {
            return &h->automations[i];
        }
    }
    return NULL;
}

static bool
auto_validate_skills(const char* project_path, const char* skills, char* err, size_t cap)
{
    if (!skills || !skills[0]) {
        return true;
    }
    char* copy = strdup(skills);
    if (!copy) {
        snprintf(err, cap, "out of memory");
        return false;
    }
    coding_skill_meta_t items[CODING_SKILL_DISCOVER_MAX];
    size_t n = coding_skills_discover(project_path, items, CODING_SKILL_DISCOVER_MAX);
    bool ok = true;
    char* save = NULL;
    for (char* tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        while (*tok == ' ') tok++;
        size_t len = strlen(tok);
        while (len > 0 && tok[len - 1] == ' ') tok[--len] = '\0';
        if (len == 0) {
            continue;
        }
        bool found = false;
        for (size_t i = 0; i < n; i++) {
            if (strcmp(items[i].name, tok) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            snprintf(err, cap, "unknown skill: %s", tok);
            ok = false;
            break;
        }
    }
    free(copy);
    return ok;
}

static bool
auto_skills_json_to_csv(const csilk_json_t* params, char* dst, size_t cap)
{
    dst[0] = '\0';
    const csilk_json_t* node = csilk_json_get(params, "skills");
    if (!node) {
        return true;
    }
    size_t used = 0;
    if (csilk_json_is_array(node)) {
        size_t n = csilk_json_array_size(node);
        for (size_t i = 0; i < n; i++) {
            const char* s = csilk_json_string_value(csilk_json_array_get(node, i));
            if (!s || !s[0]) continue;
            size_t sl = strlen(s);
            if (used + sl + 2 >= cap) return false;
            if (used > 0) dst[used++] = ',';
            memcpy(dst + used, s, sl);
            used += sl;
            dst[used] = '\0';
        }
        return true;
    }
    const char* flat = csilk_json_get_string(params, "skills");
    if (flat && flat[0]) {
        if (strlen(flat) + 1 > cap) return false;
        snprintf(dst, cap, "%s", flat);
    }
    return true;
}

static void
auto_handle_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* filter = params ? csilk_json_get_string(params, "projectPath") : NULL;
    pthread_mutex_lock(&h->lock);
    size_t idxs[APP_HOST_MAX_AUTOMATIONS];
    size_t n = 0;
    for (size_t i = 0; i < h->automation_count; i++) {
        if (filter && filter[0] && strcmp(filter, h->automations[i].project_path) != 0) continue;
        idxs[n++] = i;
    }
    for (size_t i = 1; i < n; i++) {
        size_t cur = idxs[i];
        size_t j = i;
        while (j > 0) {
            const th_automation_t* prev = &h->automations[idxs[j - 1]];
            const th_automation_t* c = &h->automations[cur];
            int cmp = strcmp(prev->name, c->name);
            if (cmp == 0) cmp = strcmp(prev->id, c->id);
            if (cmp <= 0) break;
            idxs[j] = idxs[j - 1];
            j--;
        }
        idxs[j] = cur;
    }
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        csilk_json_array_append(arr, th_auto_automation_to_json(&h->automations[idxs[i]]));
    }
    pthread_mutex_unlock(&h->lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "automations", arr);
    th_send_result(h, id_node, res);
}

static void
auto_handle_save(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* id = csilk_json_get_string(params, "id");
    const char* name = csilk_json_get_string(params, "name");
    const char* project_path = csilk_json_get_string(params, "projectPath");
    const csilk_json_t* sch = csilk_json_get(params, "schedule");
    const char* kind = sch ? csilk_json_get_string(sch, "kind") : NULL;
    const char* expr = sch ? csilk_json_get_string(sch, "expr") : NULL;
    const char* tz = sch ? csilk_json_get_string(sch, "tz") : NULL;
    const char* prompt = csilk_json_get_string(params, "prompt");
    const char* tpl_id = csilk_json_get_string(params, "threadTemplateId");
    const csilk_json_t* wt = csilk_json_get(params, "worktree");
    const char* wt_mode = wt ? csilk_json_get_string(wt, "mode") : NULL;
    const char* wt_name = wt ? csilk_json_get_string(wt, "name") : NULL;
    bool auto_cleanup = wt ? csilk_json_as_bool(csilk_json_get(wt, "autoCleanup"), true) : true;
    const char* model = csilk_json_get_string(params, "model");
    bool enabled = csilk_json_as_bool(csilk_json_get(params, "enabled"), true);
    if (!name || !name[0] || strlen(name) > 120) {
        th_send_error(h, id_node, -32602, "valid name is required");
        return;
    }
    if (!project_path || !project_path[0]) {
        th_send_error(h, id_node, -32602, "projectPath is required");
        return;
    }
    char canon[PATH_MAX];
    struct stat st;
    if (!realpath(project_path, canon) || stat(canon, &st) != 0 || !S_ISDIR(st.st_mode)) {
        th_send_error(h, id_node, -32602, "projectPath does not exist");
        return;
    }
    if (!sch || !csilk_json_is_object(sch)) {
        th_send_error(h, id_node, -32602, "schedule is required");
        return;
    }
    if (wt_mode && wt_mode[0] && strcmp(wt_mode, "project") != 0 && strcmp(wt_mode, "dedicated") != 0) {
        th_send_error(h, id_node, -32602, "invalid worktree mode");
        return;
    }
    if (!kind || (strcmp(kind, "cron") != 0 && strcmp(kind, "interval") != 0 && strcmp(kind, "once") != 0)) {
        th_send_error(h, id_node, -32602, "invalid schedule kind");
        return;
    }
    if (!expr || !expr[0]) {
        th_send_error(h, id_node, -32602, "schedule expr is required");
        return;
    }
    if (tz && tz[0] && strcmp(tz, "system") != 0) {
        th_send_error(h, id_node, -32602, "unsupported timezone");
        return;
    }
    if (!th_schedule_expr_valid(kind, expr, tz)) {
        th_send_error(h, id_node, -32602, "cron expression matches no time");
        return;
    }
    char skills_csv[512] = {0};
    if (!auto_skills_json_to_csv(params, skills_csv, sizeof(skills_csv))) {
        th_send_error(h, id_node, -32602, "skills list too long");
        return;
    }
    bool has_prompt = prompt && prompt[0];
    bool has_skills = skills_csv[0];
    bool has_tpl = tpl_id && tpl_id[0];
    int sources = (has_prompt ? 1 : 0) + (has_skills ? 1 : 0) + (has_tpl ? 1 : 0);
    if (sources > 1) {
        th_send_error(h, id_node, -32602, "at most one of prompt, skills or threadTemplateId may be set");
        return;
    }
    if (sources == 0) {
        th_send_error(h, id_node, -32602, "prompt, skills or threadTemplateId is required");
        return;
    }
    char serr[128] = {0};
    if (!auto_validate_skills(canon, skills_csv, serr, sizeof(serr))) {
        th_send_error(h, id_node, -32602, serr);
        return;
    }
    pthread_mutex_lock(&h->lock);
    if (has_tpl) {
        bool have_tpl = false;
        for (size_t i = 0; i < h->template_count; i++) {
            if (strcmp(h->templates[i].id, tpl_id) == 0) {
                have_tpl = true;
                break;
            }
        }
        if (!have_tpl) {
            pthread_mutex_unlock(&h->lock);
            th_send_error(h, id_node, -32004, "thread template not found");
            return;
        }
    }
    th_automation_t* slot = NULL;
    if (id && id[0]) {
        if (!auto_is_valid_id(id)) {
            pthread_mutex_unlock(&h->lock);
            th_send_error(h, id_node, -32602, "invalid id");
            return;
        }
        for (size_t i = 0; i < h->automation_count; i++) {
            if (strcmp(h->automations[i].id, id) == 0) {
                slot = &h->automations[i];
                break;
            }
        }
        if (!slot) {
            pthread_mutex_unlock(&h->lock);
            th_send_error(h, id_node, -32004, "automation not found");
            return;
        }
    } else {
        if (h->automation_count >= APP_HOST_MAX_AUTOMATIONS) {
            pthread_mutex_unlock(&h->lock);
            th_send_error(h, id_node, -32000, "too many automations");
            return;
        }
        slot = &h->automations[h->automation_count++];
        memset(slot, 0, sizeof(*slot));
        th_auto_gen_id("auto", slot->id, sizeof(slot->id));
    }
    char keep_id[64] = {0};
    th_auto_str_copy(keep_id, sizeof(keep_id), slot->id);
    int64_t prev_last = slot->last_run_ms;
    memset(slot, 0, sizeof(*slot));
    th_auto_str_copy(slot->id, sizeof(slot->id), keep_id);
    th_auto_str_copy(slot->name, sizeof(slot->name), name);
    th_auto_str_copy(slot->project_path, sizeof(slot->project_path), canon);
    th_auto_str_copy(slot->schedule_kind, sizeof(slot->schedule_kind), kind);
    th_auto_str_copy(slot->schedule_expr, sizeof(slot->schedule_expr), expr);
    th_auto_str_copy(slot->schedule_tz, sizeof(slot->schedule_tz), (tz && tz[0]) ? tz : "system");
    if (prompt) th_auto_str_copy(slot->prompt, sizeof(slot->prompt), prompt);
    th_auto_str_copy(slot->skills, sizeof(slot->skills), skills_csv);
    if (tpl_id) th_auto_str_copy(slot->thread_template_id, sizeof(slot->thread_template_id), tpl_id);
    th_auto_str_copy(slot->worktree_mode, sizeof(slot->worktree_mode), (wt_mode && wt_mode[0]) ? wt_mode : "project");
    if (wt_name) th_auto_str_copy(slot->worktree_name, sizeof(slot->worktree_name), wt_name);
    slot->worktree_auto_cleanup = auto_cleanup;
    if (model) th_auto_str_copy(slot->model, sizeof(slot->model), model);
    slot->enabled = enabled;
    slot->last_run_ms = prev_last;
    bool ok = false;
    int64_t next = th_schedule_next_after(slot->schedule_kind, slot->schedule_expr,
                                          slot->schedule_tz, th_automation_now_ms(), &ok);
    slot->next_run_ms = (enabled && ok) ? next : 0;
    th_automation_t snap = *slot;
    th_auto_save_automations_locked(h);
    pthread_mutex_unlock(&h->lock);
    th_automation_kick_scheduler(h);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "automation", th_auto_automation_to_json(&snap));
    th_send_result(h, id_node, res);
}

static void
auto_handle_remove(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* id = csilk_json_get_string(params, "id");
    if (!auto_is_valid_id(id)) {
        th_send_error(h, id_node, -32602, "valid id is required");
        return;
    }
    pthread_mutex_lock(&h->lock);
    size_t idx = h->automation_count;
    for (size_t i = 0; i < h->automation_count; i++) {
        if (strcmp(h->automations[i].id, id) == 0) {
            idx = i;
            break;
        }
    }
    if (idx == h->automation_count) {
        pthread_mutex_unlock(&h->lock);
        th_send_error(h, id_node, -32004, "automation not found");
        return;
    }
    char removed_id[64];
    th_auto_str_copy(removed_id, sizeof(removed_id), h->automations[idx].id);
    for (size_t j = idx; j + 1 < h->automation_count; j++) {
        h->automations[j] = h->automations[j + 1];
    }
    h->automation_count--;
    bool runs_changed = false;
    for (size_t i = 0; i < h->run_count; i++) {
        if (strcmp(h->runs[i].automation_id, removed_id) == 0 &&
            strcmp(h->runs[i].status, "pending") == 0) {
            th_auto_str_copy(h->runs[i].status, sizeof(h->runs[i].status), "cancelled");
            h->runs[i].finished_ms = th_automation_now_ms();
            runs_changed = true;
        }
    }
    if (runs_changed) {
        (void)th_automation_catalog_save_runs(h);
    }
    th_auto_save_automations_locked(h);
    pthread_mutex_unlock(&h->lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

static void
auto_handle_run_now(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* id = csilk_json_get_string(params, "id");
    if (!auto_is_valid_id(id)) {
        th_send_error(h, id_node, -32602, "valid id is required");
        return;
    }
    pthread_mutex_lock(&h->lock);
    const th_automation_t* a = auto_find_locked(h, id);
    if (!a) {
        pthread_mutex_unlock(&h->lock);
        th_send_error(h, id_node, -32004, "automation not found");
        return;
    }
    if (h->run_count < APP_HOST_MAX_RUNS) {
        h->run_count++;
    } else if (strcmp(h->runs[0].status, "running") != 0) {
        /* Only evict the oldest record when it is a terminal state; a
         * running entry must stay referenced so the scheduler reap never
         * deletes its still-in-use dedicated worktree. */
        memmove(&h->runs[0], &h->runs[1], (APP_HOST_MAX_RUNS - 1) * sizeof(th_run_t));
    } else {
        pthread_mutex_unlock(&h->lock);
        th_send_error(h, id_node, -32009, "run queue full");
        return;
    }
    th_run_t* r = &h->runs[h->run_count - 1];
    memset(r, 0, sizeof(*r));
    th_auto_gen_id("run", r->id, sizeof(r->id));
    th_auto_str_copy(r->automation_id, sizeof(r->automation_id), a->id);
    r->started_ms = th_automation_now_ms();
    th_auto_str_copy(r->status, sizeof(r->status), "pending");
    if (strcmp(a->worktree_mode, "dedicated") == 0) {
        snprintf(r->worktree_name, sizeof(r->worktree_name), "automation-%.12s-%.12s", a->id, r->id);
    }
    char run_id[64];
    th_auto_str_copy(run_id, sizeof(run_id), r->id);
    (void)th_automation_catalog_save_runs(h);
    pthread_mutex_unlock(&h->lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "runId", run_id);
    csilk_json_add_string(res, "status", "pending");
    th_send_result(h, id_node, res);
    th_automation_kick_scheduler(h);
}

static void
auto_handle_run_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* id = params ? csilk_json_get_string(params, "automationId") : NULL;
    int64_t limit = params ? csilk_json_as_int64(csilk_json_get(params, "limit"), 100) : 100;
    if (limit <= 0) limit = 100;
    if (limit > APP_HOST_MAX_RUNS) limit = APP_HOST_MAX_RUNS;
    pthread_mutex_lock(&h->lock);
    csilk_json_t* arr = csilk_json_array();
    int64_t emitted = 0;
    /* runs are appended oldest→newest, so scan backwards for newest-first */
    for (size_t k = h->run_count; k > 0 && emitted < limit; k--) {
        const th_run_t* r = &h->runs[k - 1];
        if (id && id[0] && strcmp(r->automation_id, id) != 0) continue;
        csilk_json_array_append(arr, th_auto_run_to_json(r));
        emitted++;
    }
    pthread_mutex_unlock(&h->lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "runs", arr);
    th_send_result(h, id_node, res);
}

bool
th_dispatch_automation_request(thread_host_t* h, const csilk_json_t* id_node,
                               const char* method, const csilk_json_t* params)
{
    if (strcmp(method, "workspace/automation/list") == 0) auto_handle_list(h, id_node, params);
    else if (strcmp(method, "workspace/automation/save") == 0) auto_handle_save(h, id_node, params);
    else if (strcmp(method, "workspace/automation/remove") == 0) auto_handle_remove(h, id_node, params);
    else if (strcmp(method, "workspace/automation/runNow") == 0) auto_handle_run_now(h, id_node, params);
    else if (strcmp(method, "workspace/automation/runList") == 0) auto_handle_run_list(h, id_node, params);
    else if (strcmp(method, "workspace/review/list") == 0) th_auto_handle_review_list(h, id_node, params);
    else if (strcmp(method, "workspace/review/resolve") == 0) th_auto_handle_review_resolve(h, id_node, params);
    else if (strcmp(method, "workspace/threadTemplate/list") == 0) th_auto_handle_template_list(h, id_node);
    else if (strcmp(method, "workspace/threadTemplate/save") == 0) th_auto_handle_template_save(h, id_node, params);
    else if (strcmp(method, "workspace/threadTemplate/fork") == 0) th_auto_handle_template_fork(h, id_node, params);
    else return false;
    return true;
}

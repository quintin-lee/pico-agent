#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/host/thread_host_automations_internal.h"
#include "cli/session/coding_session.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <time.h>

int64_t
th_automation_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

void
th_auto_gen_id(const char* prefix, char* dst, size_t cap)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    /* Written by the scheduler, RPC and worker threads concurrently. */
    static _Atomic unsigned seq = 0;
    seq++;
    unsigned r = (unsigned)(ts.tv_nsec >> 8) ^ (unsigned)ts.tv_sec;
    snprintf(dst, cap, "%s_%lld_%04x_%u", prefix,
             (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000, r & 0xffff, seq);
}

static bool
th_file_mode_is_private(const char* path)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    return (st.st_mode & 0777) == 0600;
}

static csilk_json_t*
th_catalog_root(int version, const char* items_key, csilk_json_t* items)
{
    csilk_json_t* root = csilk_json_object();
    csilk_json_add_int(root, "version", version);
    csilk_json_add_array(root, items_key, csilk_json_copy(items));
    return root;
}

csilk_json_t*
th_auto_load_catalog_file(thread_host_t* h, const char* filename, int expected_ver, const char* label)
{
    (void)expected_ver;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%.2000s/%.200s", h->desktop_dir, filename);
    FILE* f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || sz > 8 * 1024 * 1024) {
        fclose(f);
        if (sz <= 0) {
            return NULL;
        }
        char warn[PATH_MAX + 128];
        snprintf(warn, sizeof(warn), "corrupt %s catalog", label);
        th_add_warning(h, warn);
        return NULL;
    }
    rewind(f);
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';
    csilk_json_t* doc = csilk_json_parse(buf);
    free(buf);
    if (!doc) {
        char warn[PATH_MAX + 128];
        snprintf(warn, sizeof(warn), "corrupt %s catalog", label);
        th_add_warning(h, warn);
        return NULL;
    }
    int ver = (int)csilk_json_as_int64(csilk_json_get(doc, "version"), -1);
    if (ver == 1) {
        /* Legacy v1 files are treated as empty. */
        csilk_json_free(doc);
        return NULL;
    }
    if (ver != AUTOMATION_CATALOG_VERSION) {
        backup_corrupt_file(h, path, label);
        csilk_json_free(doc);
        return NULL;
    }
    csilk_json_t* items = NULL;
    if (strstr(label, "automation_runs")) {
        items = csilk_json_get(doc, "runs");
    } else if (strstr(label, "automations")) {
        items = csilk_json_get(doc, "automations");
    } else if (strstr(label, "review")) {
        items = csilk_json_get(doc, "items");
    } else {
        items = csilk_json_get(doc, "templates");
    }
    if (!items || !csilk_json_is_array(items)) {
        csilk_json_free(doc);
        return NULL;
    }
    csilk_json_t* root = csilk_json_object();
    csilk_json_add_array(root, "items", csilk_json_copy(items));
    csilk_json_free(doc);
    return root;
}

void
th_auto_str_copy(char* dst, size_t cap, const char* src)
{
    if (!dst || cap == 0) {
        return;
    }
    snprintf(dst, cap, "%s", src ? src : "");
}

static csilk_json_t*
auto_skills_to_json(const char* skills_csv)
{
    csilk_json_t* arr = csilk_json_array();
    if (!skills_csv || !skills_csv[0]) {
        return arr;
    }
    const char* p = skills_csv;
    while (*p) {
        const char* comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        char buf[128];
        if (len >= sizeof(buf)) {
            len = sizeof(buf) - 1;
        }
        memcpy(buf, p, len);
        buf[len] = '\0';
        if (len > 0) {
            csilk_json_array_append(arr, csilk_json_string_new(buf));
        }
        if (!comma) {
            break;
        }
        p = comma + 1;
    }
    return arr;
}

static void
auto_skills_from_json(const csilk_json_t* o, char* dst, size_t cap)
{
    dst[0] = '\0';
    const csilk_json_t* arr = csilk_json_get(o, "skills");
    if (csilk_json_is_array(arr)) {
        size_t n = csilk_json_array_size(arr);
        size_t used = 0;
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* node = csilk_json_array_get(arr, i);
            const char* sk = csilk_json_string_value(node);
            if (!sk) {
                continue;
            }
            size_t sl = strlen(sk);
            if (used + sl + 2 >= cap) {
                break;
            }
            if (used > 0) {
                dst[used++] = ',';
            }
            memcpy(dst + used, sk, sl);
            used += sl;
            dst[used] = '\0';
        }
    } else {
        const char* flat = csilk_json_get_string(o, "skills");
        if (flat) {
            th_auto_str_copy(dst, cap, flat);
        }
    }
}

csilk_json_t*
th_auto_automation_to_json(const th_automation_t* a)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "id", a->id);
    csilk_json_add_string(o, "name", a->name);
    csilk_json_add_string(o, "projectPath", a->project_path);
    csilk_json_t* sch = csilk_json_object();
    csilk_json_add_string(sch, "kind", a->schedule_kind);
    csilk_json_add_string(sch, "expr", a->schedule_expr);
    csilk_json_add_string(sch, "tz", a->schedule_tz[0] ? a->schedule_tz : "system");
    csilk_json_add_object(o, "schedule", sch);
    csilk_json_add_string(o, "prompt", a->prompt);
    csilk_json_add_array(o, "skills", auto_skills_to_json(a->skills));
    csilk_json_add_string(o, "threadTemplateId", a->thread_template_id);
    csilk_json_t* wt = csilk_json_object();
    csilk_json_add_string(wt, "mode", a->worktree_mode[0] ? a->worktree_mode : "project");
    csilk_json_add_string(wt, "name", a->worktree_name);
    csilk_json_add_bool(wt, "autoCleanup", a->worktree_auto_cleanup);
    csilk_json_add_object(o, "worktree", wt);
    csilk_json_add_string(o, "model", a->model);
    csilk_json_add_bool(o, "enabled", a->enabled);
    csilk_json_add_int(o, "nextRunMs", a->next_run_ms);
    csilk_json_add_int(o, "lastRunMs", a->last_run_ms);
    return o;
}

void
th_auto_json_into_automation(const csilk_json_t* o, th_automation_t* a)
{
    th_auto_str_copy(a->id, sizeof(a->id), csilk_json_get_string(o, "id"));
    th_auto_str_copy(a->name, sizeof(a->name), csilk_json_get_string(o, "name"));
    th_auto_str_copy(a->project_path, sizeof(a->project_path), csilk_json_get_string(o, "projectPath"));
    const csilk_json_t* sch = csilk_json_get(o, "schedule");
    if (sch && csilk_json_is_object(sch)) {
        th_auto_str_copy(a->schedule_kind, sizeof(a->schedule_kind), csilk_json_get_string(sch, "kind"));
        th_auto_str_copy(a->schedule_expr, sizeof(a->schedule_expr), csilk_json_get_string(sch, "expr"));
        th_auto_str_copy(a->schedule_tz, sizeof(a->schedule_tz), csilk_json_get_string(sch, "tz"));
    } else {
        th_auto_str_copy(a->schedule_kind, sizeof(a->schedule_kind), csilk_json_get_string(o, "scheduleKind"));
        th_auto_str_copy(a->schedule_expr, sizeof(a->schedule_expr), csilk_json_get_string(o, "scheduleExpr"));
        th_auto_str_copy(a->schedule_tz, sizeof(a->schedule_tz), csilk_json_get_string(o, "scheduleTz"));
    }
    th_auto_str_copy(a->prompt, sizeof(a->prompt), csilk_json_get_string(o, "prompt"));
    auto_skills_from_json(o, a->skills, sizeof(a->skills));
    th_auto_str_copy(a->thread_template_id, sizeof(a->thread_template_id), csilk_json_get_string(o, "threadTemplateId"));
    const csilk_json_t* wt = csilk_json_get(o, "worktree");
    if (wt && csilk_json_is_object(wt)) {
        th_auto_str_copy(a->worktree_mode, sizeof(a->worktree_mode), csilk_json_get_string(wt, "mode"));
        th_auto_str_copy(a->worktree_name, sizeof(a->worktree_name), csilk_json_get_string(wt, "name"));
        a->worktree_auto_cleanup = csilk_json_as_bool(csilk_json_get(wt, "autoCleanup"), false);
    } else {
        th_auto_str_copy(a->worktree_mode, sizeof(a->worktree_mode), csilk_json_get_string(o, "worktreeMode"));
        th_auto_str_copy(a->worktree_name, sizeof(a->worktree_name), csilk_json_get_string(o, "worktreeName"));
        a->worktree_auto_cleanup = csilk_json_as_bool(csilk_json_get(o, "worktreeAutoCleanup"), false);
    }
    th_auto_str_copy(a->model, sizeof(a->model), csilk_json_get_string(o, "model"));
    a->enabled = csilk_json_as_bool(csilk_json_get(o, "enabled"), true);
    a->next_run_ms = csilk_json_as_int64(csilk_json_get(o, "nextRunMs"), 0);
    a->last_run_ms = csilk_json_as_int64(csilk_json_get(o, "lastRunMs"), 0);
}

csilk_json_t*
th_auto_run_to_json(const th_run_t* r)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "id", r->id);
    csilk_json_add_string(o, "automationId", r->automation_id);
    csilk_json_add_int(o, "startedMs", r->started_ms);
    csilk_json_add_int(o, "finishedMs", r->finished_ms);
    csilk_json_add_string(o, "status", r->status);
    csilk_json_add_string(o, "threadId", r->thread_id);
    csilk_json_t* wt = csilk_json_object();
    csilk_json_add_string(wt, "name", r->worktree_name);
    csilk_json_add_bool(wt, "removed", r->worktree_removed);
    csilk_json_add_object(o, "worktree", wt);
    csilk_json_add_string(o, "summary", r->summary);
    csilk_json_add_string(o, "error", r->error);
    return o;
}

void
th_auto_json_into_run(const csilk_json_t* o, th_run_t* r)
{
    th_auto_str_copy(r->id, sizeof(r->id), csilk_json_get_string(o, "id"));
    th_auto_str_copy(r->automation_id, sizeof(r->automation_id), csilk_json_get_string(o, "automationId"));
    r->started_ms = csilk_json_as_int64(csilk_json_get(o, "startedMs"), 0);
    r->finished_ms = csilk_json_as_int64(csilk_json_get(o, "finishedMs"), 0);
    th_auto_str_copy(r->status, sizeof(r->status), csilk_json_get_string(o, "status"));
    th_auto_str_copy(r->thread_id, sizeof(r->thread_id), csilk_json_get_string(o, "threadId"));
    const csilk_json_t* wt = csilk_json_get(o, "worktree");
    if (wt && csilk_json_is_object(wt)) {
        th_auto_str_copy(r->worktree_name, sizeof(r->worktree_name), csilk_json_get_string(wt, "name"));
        r->worktree_removed = csilk_json_as_bool(csilk_json_get(wt, "removed"), false);
    } else {
        th_auto_str_copy(r->worktree_name, sizeof(r->worktree_name), csilk_json_get_string(o, "worktreeName"));
        r->worktree_removed = csilk_json_as_bool(csilk_json_get(o, "worktreeRemoved"), false);
    }
    th_auto_str_copy(r->summary, sizeof(r->summary), csilk_json_get_string(o, "summary"));
    th_auto_str_copy(r->error, sizeof(r->error), csilk_json_get_string(o, "error"));
}

csilk_json_t*
th_auto_review_to_json(const th_review_t* v)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "id", v->id);
    csilk_json_add_string(o, "automationId", v->automation_id);
    csilk_json_add_string(o, "runId", v->run_id);
    csilk_json_add_string(o, "threadId", v->thread_id);
    csilk_json_add_string(o, "title", v->title);
    csilk_json_add_string(o, "content", v->content);
    csilk_json_add_int(o, "createdMs", v->created_ms);
    csilk_json_add_string(o, "status", v->status);
    csilk_json_add_int(o, "resolvedMs", v->resolved_ms);
    return o;
}

void
th_auto_json_into_review(const csilk_json_t* o, th_review_t* v)
{
    th_auto_str_copy(v->id, sizeof(v->id), csilk_json_get_string(o, "id"));
    th_auto_str_copy(v->automation_id, sizeof(v->automation_id), csilk_json_get_string(o, "automationId"));
    th_auto_str_copy(v->run_id, sizeof(v->run_id), csilk_json_get_string(o, "runId"));
    th_auto_str_copy(v->thread_id, sizeof(v->thread_id), csilk_json_get_string(o, "threadId"));
    th_auto_str_copy(v->title, sizeof(v->title), csilk_json_get_string(o, "title"));
    th_auto_str_copy(v->content, sizeof(v->content), csilk_json_get_string(o, "content"));
    v->created_ms = csilk_json_as_int64(csilk_json_get(o, "createdMs"), 0);
    th_auto_str_copy(v->status, sizeof(v->status), csilk_json_get_string(o, "status"));
    v->resolved_ms = csilk_json_as_int64(csilk_json_get(o, "resolvedMs"), 0);
}

csilk_json_t*
th_auto_template_to_json(const th_template_t* t)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "id", t->id);
    csilk_json_add_string(o, "name", t->name);
    csilk_json_add_string(o, "projectPath", t->project_path);
    csilk_json_add_string(o, "systemPrompt", t->system_prompt);
    csilk_json_add_string(o, "firstPrompt", t->first_prompt);
    csilk_json_t* wt = csilk_json_object();
    csilk_json_add_string(wt, "mode", t->worktree_mode[0] ? t->worktree_mode : "project");
    csilk_json_add_string(wt, "name", t->worktree_name);
    csilk_json_add_object(o, "worktree", wt);
    csilk_json_add_string(o, "model", t->model);
    csilk_json_add_int(o, "createdAtMs", t->created_at_ms);
    return o;
}

void
th_auto_json_into_template(const csilk_json_t* o, th_template_t* t)
{
    th_auto_str_copy(t->id, sizeof(t->id), csilk_json_get_string(o, "id"));
    th_auto_str_copy(t->name, sizeof(t->name), csilk_json_get_string(o, "name"));
    th_auto_str_copy(t->project_path, sizeof(t->project_path), csilk_json_get_string(o, "projectPath"));
    th_auto_str_copy(t->system_prompt, sizeof(t->system_prompt), csilk_json_get_string(o, "systemPrompt"));
    th_auto_str_copy(t->first_prompt, sizeof(t->first_prompt), csilk_json_get_string(o, "firstPrompt"));
    const csilk_json_t* wt = csilk_json_get(o, "worktree");
    if (wt && csilk_json_is_object(wt)) {
        th_auto_str_copy(t->worktree_mode, sizeof(t->worktree_mode), csilk_json_get_string(wt, "mode"));
        th_auto_str_copy(t->worktree_name, sizeof(t->worktree_name), csilk_json_get_string(wt, "name"));
    } else {
        th_auto_str_copy(t->worktree_mode, sizeof(t->worktree_mode), csilk_json_get_string(o, "worktreeMode"));
        th_auto_str_copy(t->worktree_name, sizeof(t->worktree_name), csilk_json_get_string(o, "worktreeName"));
    }
    th_auto_str_copy(t->model, sizeof(t->model), csilk_json_get_string(o, "model"));
    t->created_at_ms = csilk_json_as_int64(csilk_json_get(o, "createdAtMs"), 0);
}

static int
th_save_array_file(thread_host_t* h, const char* filename, const char* items_key,
                   csilk_json_t* items, int expected_ver)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%.2000s/%.200s", h->desktop_dir, filename);
    csilk_json_t* root = th_catalog_root(expected_ver, items_key, items);
    int rc = th_write_json_atomic(path, root);
    csilk_json_free(root);
    if (rc != 0) {
        char warn[PATH_MAX + 128];
        snprintf(warn, sizeof(warn), "failed to write %s catalog", filename);
        th_add_warning(h, warn);
    }
    (void)th_file_mode_is_private(path);
    return rc;
}

static void
th_save_automations_locked(thread_host_t* h)
{
    csilk_json_t* items = csilk_json_array();
    for (size_t i = 0; i < h->automation_count; i++) {
        csilk_json_array_append(items, th_auto_automation_to_json(&h->automations[i]));
    }
    (void)th_save_array_file(h, "automations.json", "automations", items, AUTOMATION_CATALOG_VERSION);
    csilk_json_free(items);
}

int
th_automation_catalog_save_runs(thread_host_t* h)
{
    csilk_json_t* items = csilk_json_array();
    for (size_t i = 0; i < h->run_count; i++) {
        csilk_json_array_append(items, th_auto_run_to_json(&h->runs[i]));
    }
    int rc = th_save_array_file(h, "automation_runs.json", "runs", items, AUTOMATION_CATALOG_VERSION);
    csilk_json_free(items);
    return rc;
}

static void
th_save_reviews_locked(thread_host_t* h)
{
    csilk_json_t* items = csilk_json_array();
    for (size_t i = 0; i < h->review_count; i++) {
        csilk_json_array_append(items, th_auto_review_to_json(&h->reviews[i]));
    }
    (void)th_save_array_file(h, "review_queue.json", "items", items, AUTOMATION_CATALOG_VERSION);
    csilk_json_free(items);
}

static void
th_save_templates_locked(thread_host_t* h)
{
    csilk_json_t* items = csilk_json_array();
    for (size_t i = 0; i < h->template_count; i++) {
        csilk_json_array_append(items, th_auto_template_to_json(&h->templates[i]));
    }
    (void)th_save_array_file(h, "thread_templates.json", "templates", items, AUTOMATION_CATALOG_VERSION);
    csilk_json_free(items);
}

void
th_auto_save_automations_locked(thread_host_t* h)
{
    th_save_automations_locked(h);
}

void
th_auto_save_templates_locked(thread_host_t* h)
{
    th_save_templates_locked(h);
}

void
th_automation_catalog_shutdown(thread_host_t* h)
{
    pthread_mutex_lock(&h->lock);
    bool changed = false;
    for (size_t i = 0; i < h->run_count; i++) {
        if (strcmp(h->runs[i].status, "running") == 0 ||
            strcmp(h->runs[i].status, "pending") == 0) {
            th_auto_str_copy(h->runs[i].status, sizeof(h->runs[i].status), "cancelled");
            h->runs[i].finished_ms = th_automation_now_ms();
            changed = true;
        }
    }
    if (changed) {
        (void)th_automation_catalog_save_runs(h);
    }
    pthread_mutex_unlock(&h->lock);
}

void
th_auto_save_reviews_locked(thread_host_t* h)
{
    th_save_reviews_locked(h);
}

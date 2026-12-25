#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/host/thread_host_automations_internal.h"
#include "cli/session/coding_session.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>


void
th_automation_catalog_free(thread_host_t* h)
{
    free(h->automations);
    h->automations = NULL;
    h->automation_count = 0;
    free(h->runs);
    h->runs = NULL;
    h->run_count = 0;
    free(h->reviews);
    h->reviews = NULL;
    h->review_count = 0;
    free(h->templates);
    h->templates = NULL;
    h->template_count = 0;
    free(h->auto_runs);
    h->auto_runs = NULL;
    h->auto_run_count = 0;
}

static void
th_recover_runs_locked(thread_host_t* h, int64_t now)
{
    for (size_t i = 0; i < h->run_count; i++) {
        th_run_t* r = &h->runs[i];
        if (strcmp(r->status, "running") == 0) {
            th_auto_str_copy(r->status, sizeof(r->status), "skipped");
            th_auto_str_copy(r->error, sizeof(r->error), "host restarted");
            r->finished_ms = now;
        } else if (strcmp(r->status, "pending") == 0 &&
                   now - r->started_ms > AUTO_PENDING_GRACE_MS) {
            th_auto_str_copy(r->status, sizeof(r->status), "skipped");
            th_auto_str_copy(r->error, sizeof(r->error), "host restarted");
            r->finished_ms = now;
        }
    }
}

static char*
th_read_small_file(const char* path, size_t max_len)
{
    FILE* f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz < 0 || (size_t)sz > max_len) {
        fclose(f);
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
    return buf;
}

char*
th_auto_extract_last_summary(const char* session_id, size_t cap)
{
    char* out = (char*)calloc(1, cap);
    if (!out) {
        return NULL;
    }
    char dir[PATH_MAX];
    if (!pico_cli_session_get_dir(dir, sizeof(dir))) {
        return out;
    }
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%.2000s/%.200s.json", dir, session_id);
    char* raw = th_read_small_file(path, 4 * 1024 * 1024);
    if (!raw) {
        return out;
    }
    csilk_json_t* doc = csilk_json_parse(raw);
    free(raw);
    if (!doc) {
        return out;
    }
    const csilk_json_t* hist = csilk_json_get(doc, "messages");
    size_t n = csilk_json_is_array(hist) ? csilk_json_array_size(hist) : 0;
    const csilk_json_t* last = NULL;
    for (size_t i = n; i > 0; i--) {
        const csilk_json_t* it = csilk_json_array_get(hist, i - 1);
        const char* role = it ? csilk_json_get_string(it, "role") : NULL;
        if (role && strcmp(role, "assistant") == 0) {
            const char* content = csilk_json_get_string(it, "content");
            if (content && content[0]) {
                last = it;
                break;
            }
        }
    }
    if (last) {
        const char* content = csilk_json_get_string(last, "content");
        size_t len = strlen(content);
        size_t max_copy = cap - 1;
        if (len > max_copy) {
            /* UTF-8-safe truncation. */
            size_t cut = max_copy;
            while (cut > 0 && ((unsigned char)content[cut] & 0xC0) == 0x80) {
                cut--;
            }
            len = cut;
        }
        memcpy(out, content, len);
        out[len] = '\0';
    }
    csilk_json_free(doc);
    return out;
}

const th_automation_t*
th_auto_find_automation_locked(const thread_host_t* h, const char* id)
{
    for (size_t i = 0; i < h->automation_count; i++) {
        if (strcmp(h->automations[i].id, id) == 0) {
            return &h->automations[i];
        }
    }
    return NULL;
}

int
th_automation_catalog_load(thread_host_t* h)
{
    if (h->automations_loaded) {
        return 0;
    }
    int64_t now = th_automation_now_ms();
    if (!h->automations) h->automations = (th_automation_t*)calloc(APP_HOST_MAX_AUTOMATIONS, sizeof(th_automation_t));
    if (!h->runs) h->runs = (th_run_t*)calloc(APP_HOST_MAX_RUNS, sizeof(th_run_t));
    if (!h->reviews) h->reviews = (th_review_t*)calloc(APP_HOST_MAX_REVIEWS, sizeof(th_review_t));
    if (!h->templates) h->templates = (th_template_t*)calloc(APP_HOST_MAX_TEMPLATES, sizeof(th_template_t));
    if (!h->auto_runs) h->auto_runs = (th_auto_run_ctx_t*)calloc(64, sizeof(th_auto_run_ctx_t));
    if (!h->automations || !h->runs || !h->reviews || !h->templates || !h->auto_runs) {
        return -1;
    }
    csilk_json_t* auto_doc = th_auto_load_catalog_file(h, "automations.json", AUTOMATION_CATALOG_VERSION, "automations");
    if (auto_doc) {
        const csilk_json_t* items = csilk_json_get(auto_doc, "items");
        size_t n = csilk_json_array_size(items);
        if (n > APP_HOST_MAX_AUTOMATIONS) n = APP_HOST_MAX_AUTOMATIONS;
        if (h->automations) {
            for (size_t i = 0; i < n; i++) {
                const csilk_json_t* o = csilk_json_array_get(items, i);
                if (!o) continue;
                th_auto_json_into_automation(o, &h->automations[h->automation_count++]);
            }
        }
        csilk_json_free(auto_doc);
    }
    for (size_t i = 0; i < h->automation_count; i++) {
        th_automation_t* a = &h->automations[i];
        if (!a->enabled) continue;
        bool ok = false;
        int64_t next = th_schedule_next_after(a->schedule_kind, a->schedule_expr,
                                              a->schedule_tz, now, &ok);
        if (ok && (a->next_run_ms <= 0 || a->next_run_ms < now)) {
            a->next_run_ms = next;
        }
    }
    csilk_json_t* run_doc = th_auto_load_catalog_file(h, "automation_runs.json", AUTOMATION_CATALOG_VERSION, "automation_runs");
    if (run_doc) {
        const csilk_json_t* items = csilk_json_get(run_doc, "items");
        size_t n = csilk_json_array_size(items);
        if (n > APP_HOST_MAX_RUNS) n = APP_HOST_MAX_RUNS;
        if (h->runs) {
            for (size_t i = 0; i < n; i++) {
                const csilk_json_t* o = csilk_json_array_get(items, i);
                if (!o) continue;
                th_auto_json_into_run(o, &h->runs[h->run_count++]);
            }
        }
        csilk_json_free(run_doc);
    }
    th_recover_runs_locked(h, now);
    csilk_json_t* rev_doc = th_auto_load_catalog_file(h, "review_queue.json", AUTOMATION_CATALOG_VERSION, "review_queue");
    if (rev_doc) {
        const csilk_json_t* items = csilk_json_get(rev_doc, "items");
        size_t n = csilk_json_array_size(items);
        if (n > APP_HOST_MAX_REVIEWS) n = APP_HOST_MAX_REVIEWS;
        if (h->reviews) {
            for (size_t i = 0; i < n; i++) {
                const csilk_json_t* o = csilk_json_array_get(items, i);
                if (!o) continue;
                th_auto_json_into_review(o, &h->reviews[h->review_count++]);
            }
        }
        csilk_json_free(rev_doc);
    }
    csilk_json_t* tpl_doc = th_auto_load_catalog_file(h, "thread_templates.json", AUTOMATION_CATALOG_VERSION, "thread_templates");
    if (tpl_doc) {
        const csilk_json_t* items = csilk_json_get(tpl_doc, "items");
        size_t n = csilk_json_array_size(items);
        if (n > APP_HOST_MAX_TEMPLATES) n = APP_HOST_MAX_TEMPLATES;
        if (h->templates) {
            for (size_t i = 0; i < n; i++) {
                const csilk_json_t* o = csilk_json_array_get(items, i);
                if (!o) continue;
                th_auto_json_into_template(o, &h->templates[h->template_count++]);
            }
        }
        csilk_json_free(tpl_doc);
    }
    h->heartbeat_interval_ms = 30000;
    h->automations_loaded = true;
    return 0;
}

void
th_auto_enqueue_review(thread_host_t* h, const th_automation_t* a,
                       const th_run_t* r, const char* summary)
{
    pthread_mutex_lock(&h->lock);
    if (h->review_count >= APP_HOST_MAX_REVIEWS) {
        memmove(&h->reviews[0], &h->reviews[1],
                (APP_HOST_MAX_REVIEWS - 1) * sizeof(th_review_t));
        h->review_count = APP_HOST_MAX_REVIEWS - 1;
    }
    th_review_t* v = &h->reviews[h->review_count++];
    memset(v, 0, sizeof(*v));
    th_auto_gen_id("review", v->id, sizeof(v->id));
    th_auto_str_copy(v->automation_id, sizeof(v->automation_id), a->id);
    th_auto_str_copy(v->run_id, sizeof(v->run_id), r->id);
    th_auto_str_copy(v->thread_id, sizeof(v->thread_id), r->thread_id);
    snprintf(v->title, sizeof(v->title), "Review: %.100s", a->name[0] ? a->name : "automation");
    th_auto_str_copy(v->content, sizeof(v->content), summary ? summary : "");
    v->created_ms = th_automation_now_ms();
    th_auto_str_copy(v->status, sizeof(v->status), "pending");
    th_review_t copy = *v;
    (void)th_auto_save_reviews_locked(h);
    pthread_mutex_unlock(&h->lock);
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_object(p, "item", th_auto_review_to_json(&copy));
    th_send_notification(h, "workspace/review/updated", p);
}

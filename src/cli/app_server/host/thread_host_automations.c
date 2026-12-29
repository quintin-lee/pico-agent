#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/host/thread_host_automations_internal.h"
#include "cli/session/coding_session.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Automation catalog persistence: on-disk load/save of the four catalog
 * files (automations, runs, review queue, thread templates) plus host
 * shutdown recovery. The record <-> JSON codec lives in
 * thread_host_automations_json.c. */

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

static csilk_json_t*
th_catalog_root(int version, const char* items_key, csilk_json_t* items)
{
    csilk_json_t* root = csilk_json_object();
    csilk_json_add_int(root, "version", version);
    csilk_json_add_array(root, items_key, csilk_json_copy(items));
    return root;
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
th_auto_save_reviews_locked(thread_host_t* h)
{
    th_save_reviews_locked(h);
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
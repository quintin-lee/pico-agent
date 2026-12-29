#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/host/thread_host_automations_internal.h"
#include <stdio.h>
#include <string.h>

/* workspace/automation run lifecycle RPCs (remove / runNow / runList),
 * split out of thread_host_automations_rpc.c (definition CRUD) to keep each
 * translation unit under the file-size thresholds. */

void
th_auto_handle_remove(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* id = csilk_json_get_string(params, "id");
    if (!th_auto_is_valid_id(id)) {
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

void
th_auto_handle_run_now(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* id = csilk_json_get_string(params, "id");
    if (!th_auto_is_valid_id(id)) {
        th_send_error(h, id_node, -32602, "valid id is required");
        return;
    }
    pthread_mutex_lock(&h->lock);
    const th_automation_t* a = th_auto_find_locked(h, id);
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

void
th_auto_handle_run_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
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
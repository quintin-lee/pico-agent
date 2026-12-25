#include "services/ai/runner/runner_broker_priv.h"

#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

pthread_mutex_t  runner_broker_priv_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t   runner_broker_priv_cond = PTHREAD_COND_INITIALIZER;
bool             runner_broker_priv_shutdown = false;
runner_info_t    runner_broker_priv_runners[RUNNER_MAX_RUNNERS];
bool             runner_broker_priv_runner_used[RUNNER_MAX_RUNNERS];
bool             runner_broker_priv_runner_polling[RUNNER_MAX_RUNNERS];
int              runner_broker_priv_active_polls = 0;
int              runner_broker_priv_max_concurrent_polls = 0;
runner_job_t     runner_broker_priv_jobs[RUNNER_MAX_JOBS];
cloud_approval_t runner_broker_priv_approvals[RUNNER_MAX_APPROVALS];

void
runner_broker_priv_gen_id(const char* prefix, char* out, size_t cap)
{
    unsigned char buf[12];
    if (RAND_bytes(buf, sizeof(buf)) != 1) {
        int64_t now = (int64_t)time(NULL);
        snprintf(out, cap, "%s_%lld_%u", prefix, (long long)now, (unsigned)rand());
        return;
    }
    size_t pos = (size_t)snprintf(out, cap, "%s_", prefix);
    for (size_t i = 0; i < sizeof(buf) && pos + 3 < cap; i++) {
        pos += (size_t)snprintf(out + pos, cap - pos, "%02x", buf[i]);
    }
}

void
runner_broker_priv_free_job_slot_locked(runner_job_t* j)
{
    free(j->args_json);
    free(j->result_json);
    free(j->output_text);
    free(j->diff_path);
    free(j->diff_text);
    memset(j, 0, sizeof(*j));
}

void
runner_broker_init(void)
{
    pthread_mutex_lock(&runner_broker_priv_lock);
    runner_broker_priv_shutdown = false;
    memset(runner_broker_priv_runners, 0, sizeof(runner_broker_priv_runners));
    memset(runner_broker_priv_runner_used, 0, sizeof(runner_broker_priv_runner_used));
    memset(runner_broker_priv_runner_polling, 0, sizeof(runner_broker_priv_runner_polling));
    runner_broker_priv_active_polls = 0;
    runner_broker_priv_max_concurrent_polls = 0;
    memset(runner_broker_priv_jobs, 0, sizeof(runner_broker_priv_jobs));
    memset(runner_broker_priv_approvals, 0, sizeof(runner_broker_priv_approvals));
    pthread_mutex_unlock(&runner_broker_priv_lock);
}

void
runner_broker_set_max_concurrent_polls(int max_polls)
{
    pthread_mutex_lock(&runner_broker_priv_lock);
    runner_broker_priv_max_concurrent_polls = max_polls > 0 ? max_polls : 0;
    pthread_mutex_unlock(&runner_broker_priv_lock);
}

void
runner_broker_shutdown(void)
{
    pthread_mutex_lock(&runner_broker_priv_lock);
    runner_broker_priv_shutdown = true;
    for (int i = 0; i < RUNNER_MAX_JOBS; i++) {
        if (runner_broker_priv_jobs[i].in_use && !runner_broker_priv_jobs[i].completed) {
            runner_broker_priv_jobs[i].failed = true;
            runner_broker_priv_jobs[i].completed = true;
        }
    }
    pthread_cond_broadcast(&runner_broker_priv_cond);
    pthread_mutex_unlock(&runner_broker_priv_lock);
}

int
runner_broker_priv_find_runner_idx_locked(int64_t user_id, const char* runner_id)
{
    if (!runner_id || !runner_id[0]) {
        return -1;
    }
    for (int i = 0; i < RUNNER_MAX_RUNNERS; i++) {
        if (runner_broker_priv_runner_used[i] && runner_broker_priv_runners[i].user_id == user_id &&
            strcmp(runner_broker_priv_runners[i].runner_id, runner_id) == 0) {
            return i;
        }
    }
    return -1;
}

ai_sandbox_mode_t
runner_broker_max_sandbox_mode(void)
{
    const char* env_val = getenv("PICO_RUNNER_MAX_SANDBOX_MODE");
    if (!env_val || !env_val[0]) {
        return AI_SANDBOX_WORKSPACE_WRITE;
    }
    return ai_sandbox_mode_from_string(env_val);
}

int
runner_broker_register(int64_t              user_id,
                       const char*          name,
                       const char*          hostname,
                       const char*          os,
                       const char*          workspace_root,
                       const char*          workspace_context,
                       ai_sandbox_mode_t    sandbox_mode,
                       ai_approval_policy_t approval_policy,
                       char*                out_runner_id,
                       size_t               id_cap)
{
    if (user_id <= 0 || !out_runner_id || id_cap < 16) {
        return -1;
    }
    int64_t now = (int64_t)time(NULL);
    pthread_mutex_lock(&runner_broker_priv_lock);
    int user_count = 0;
    for (int i = 0; i < RUNNER_MAX_RUNNERS; i++) {
        if (runner_broker_priv_runner_used[i] && runner_broker_priv_runners[i].user_id == user_id &&
            (now - runner_broker_priv_runners[i].last_seen_at <= RUNNER_STALE_SECONDS * 5)) {
            user_count++;
        }
    }
    if (user_count >= RUNNER_MAX_PER_USER) {
        pthread_mutex_unlock(&runner_broker_priv_lock);
        return -1;
    }
    int slot = -1;
    for (int i = 0; i < RUNNER_MAX_RUNNERS; i++) {
        if (!runner_broker_priv_runner_used[i]) {
            slot = i;
            break;
        }
        if (now - runner_broker_priv_runners[i].last_seen_at > RUNNER_STALE_SECONDS * 5) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&runner_broker_priv_lock);
        return -1;
    }
    runner_broker_priv_runner_polling[slot] = false;
    runner_info_t* r = &runner_broker_priv_runners[slot];
    memset(r, 0, sizeof(*r));
    runner_broker_priv_gen_id("rnr", r->runner_id, sizeof(r->runner_id));
    r->user_id = user_id;
    snprintf(r->name, sizeof(r->name), "%s", (name && name[0]) ? name : "local-runner");
    snprintf(r->hostname, sizeof(r->hostname), "%s", hostname ? hostname : "");
    snprintf(r->os, sizeof(r->os), "%s", os ? os : "");
    snprintf(r->workspace_root,
             sizeof(r->workspace_root),
             "%s",
             workspace_root ? workspace_root : "");
    snprintf(r->workspace_context,
             sizeof(r->workspace_context),
             "%s",
             workspace_context ? workspace_context : "");
    ai_sandbox_mode_t max_sb = runner_broker_max_sandbox_mode();
    if (sandbox_mode > max_sb) {
        sandbox_mode = max_sb;
    }
    r->sandbox_mode = sandbox_mode;
    r->approval_policy = approval_policy;
    r->registered_at = now;
    r->last_seen_at = now;
    r->online = true;
    runner_broker_priv_runner_used[slot] = true;
    snprintf(out_runner_id, id_cap, "%s", r->runner_id);
    pthread_mutex_unlock(&runner_broker_priv_lock);
    return 0;
}

csilk_json_t*
runner_broker_list_for_user(int64_t user_id)
{
    csilk_json_t* arr = csilk_json_array();
    int64_t       now = (int64_t)time(NULL);
    pthread_mutex_lock(&runner_broker_priv_lock);
    for (int i = 0; i < RUNNER_MAX_RUNNERS; i++) {
        if (!runner_broker_priv_runner_used[i] ||
            runner_broker_priv_runners[i].user_id != user_id) {
            continue;
        }
        bool online = runner_broker_priv_runners[i].online &&
                      (now - runner_broker_priv_runners[i].last_seen_at <= RUNNER_STALE_SECONDS);
        csilk_json_t* obj = csilk_json_object();
        csilk_json_add_string(obj, "runner_id", runner_broker_priv_runners[i].runner_id);
        csilk_json_add_string(obj, "name", runner_broker_priv_runners[i].name);
        csilk_json_add_string(obj, "hostname", runner_broker_priv_runners[i].hostname);
        csilk_json_add_string(obj, "os", runner_broker_priv_runners[i].os);
        csilk_json_add_string(obj, "workspace_root", runner_broker_priv_runners[i].workspace_root);
        csilk_json_add_string(
            obj,
            "sandbox_mode",
            ai_sandbox_mode_to_string(runner_broker_priv_runners[i].sandbox_mode));
        csilk_json_add_string(
            obj,
            "approval_policy",
            ai_approval_policy_to_string(runner_broker_priv_runners[i].approval_policy));
        csilk_json_add_bool(obj, "online", online);
        csilk_json_add_number(obj, "last_seen_at", (double)runner_broker_priv_runners[i].last_seen_at);
        csilk_json_array_append(arr, obj);
    }
    pthread_mutex_unlock(&runner_broker_priv_lock);
    return arr;
}

int
runner_broker_get(int64_t user_id, const char* runner_id, runner_info_t* out_info)
{
    int64_t now = (int64_t)time(NULL);
    pthread_mutex_lock(&runner_broker_priv_lock);
    int idx = runner_broker_priv_find_runner_idx_locked(user_id, runner_id);
    if (idx < 0 || !runner_broker_priv_runners[idx].online ||
        (now - runner_broker_priv_runners[idx].last_seen_at > RUNNER_STALE_SECONDS)) {
        pthread_mutex_unlock(&runner_broker_priv_lock);
        return -1;
    }
    if (out_info) {
        *out_info = runner_broker_priv_runners[idx];
    }
    pthread_mutex_unlock(&runner_broker_priv_lock);
    return 0;
}

int
runner_broker_unregister(int64_t user_id, const char* runner_id)
{
    pthread_mutex_lock(&runner_broker_priv_lock);
    int idx = runner_broker_priv_find_runner_idx_locked(user_id, runner_id);
    if (idx < 0) {
        pthread_mutex_unlock(&runner_broker_priv_lock);
        return -1;
    }
    for (int i = 0; i < RUNNER_MAX_JOBS; i++) {
        if (runner_broker_priv_jobs[i].in_use && runner_broker_priv_jobs[i].user_id == user_id &&
            strcmp(runner_broker_priv_jobs[i].runner_id, runner_id) == 0 &&
            !runner_broker_priv_jobs[i].completed) {
            runner_broker_priv_jobs[i].failed = true;
            runner_broker_priv_jobs[i].completed = true;
            runner_broker_priv_jobs[i].result_json = strdup("{\"error\":\"runner disconnected\"}");
        }
    }
    runner_broker_priv_runner_used[idx] = false;
    runner_broker_priv_runner_polling[idx] = false;
    memset(&runner_broker_priv_runners[idx], 0, sizeof(runner_broker_priv_runners[idx]));
    pthread_cond_broadcast(&runner_broker_priv_cond);
    pthread_mutex_unlock(&runner_broker_priv_lock);
    return 0;
}

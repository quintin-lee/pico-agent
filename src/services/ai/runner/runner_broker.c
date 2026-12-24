#include "services/ai/runner/runner_broker.h"
#include "common/sse_async.h"

#include <openssl/rand.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define RUNNER_MAX_RUNNERS 64
#define RUNNER_MAX_PER_USER 8
#define RUNNER_MAX_JOBS 128
#define RUNNER_MAX_APPROVALS 64
#define RUNNER_STALE_SECONDS 60
#define RUNNER_MAX_POLL_MS 20000

typedef struct {
    bool                 in_use;
    bool                 claimed;
    bool                 completed;
    bool                 failed;
    char                 job_id[64];
    char                 runner_id[64];
    int64_t              user_id;
    char                 call_id[128];
    char                 tool_name[64];
    char*                args_json;
    char*                result_json;
    char*                output_text;
    char*                diff_path;
    char*                diff_text;
    int64_t              created_at;
} runner_job_t;

typedef struct {
    bool                   in_use;
    bool                   resolved;
    int64_t                user_id;
    int64_t                session_id;
    char                   request_id[64];
    ai_approval_decision_t decision;
    char                   feedback[512];
} cloud_approval_t;

static pthread_mutex_t  s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   s_cond = PTHREAD_COND_INITIALIZER;
static bool             s_shutdown = false;
static runner_info_t    s_runners[RUNNER_MAX_RUNNERS];
static bool             s_runner_used[RUNNER_MAX_RUNNERS];
static bool             s_runner_polling[RUNNER_MAX_RUNNERS];
static int              s_active_polls = 0;
static int              s_max_concurrent_polls = 0;
static runner_job_t     s_jobs[RUNNER_MAX_JOBS];
static cloud_approval_t s_approvals[RUNNER_MAX_APPROVALS];

static void
gen_id(const char* prefix, char* out, size_t cap)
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

static void
free_job_slot_locked(runner_job_t* j)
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
    pthread_mutex_lock(&s_lock);
    s_shutdown = false;
    memset(s_runners, 0, sizeof(s_runners));
    memset(s_runner_used, 0, sizeof(s_runner_used));
    memset(s_runner_polling, 0, sizeof(s_runner_polling));
    s_active_polls = 0;
    s_max_concurrent_polls = 0;
    memset(s_jobs, 0, sizeof(s_jobs));
    memset(s_approvals, 0, sizeof(s_approvals));
    pthread_mutex_unlock(&s_lock);
}

void
runner_broker_set_max_concurrent_polls(int max_polls)
{
    pthread_mutex_lock(&s_lock);
    s_max_concurrent_polls = max_polls > 0 ? max_polls : 0;
    pthread_mutex_unlock(&s_lock);
}

void
runner_broker_shutdown(void)
{
    pthread_mutex_lock(&s_lock);
    s_shutdown = true;
    for (int i = 0; i < RUNNER_MAX_JOBS; i++) {
        if (s_jobs[i].in_use && !s_jobs[i].completed) {
            s_jobs[i].failed = true;
            s_jobs[i].completed = true;
        }
    }
    pthread_cond_broadcast(&s_cond);
    pthread_mutex_unlock(&s_lock);
}

static int
find_runner_idx_locked(int64_t user_id, const char* runner_id)
{
    if (!runner_id || !runner_id[0]) {
        return -1;
    }
    for (int i = 0; i < RUNNER_MAX_RUNNERS; i++) {
        if (s_runner_used[i] && s_runners[i].user_id == user_id &&
            strcmp(s_runners[i].runner_id, runner_id) == 0) {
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
    pthread_mutex_lock(&s_lock);
    int user_count = 0;
    for (int i = 0; i < RUNNER_MAX_RUNNERS; i++) {
        if (s_runner_used[i] && s_runners[i].user_id == user_id &&
            (now - s_runners[i].last_seen_at <= RUNNER_STALE_SECONDS * 5)) {
            user_count++;
        }
    }
    if (user_count >= RUNNER_MAX_PER_USER) {
        pthread_mutex_unlock(&s_lock);
        return -1;
    }
    int slot = -1;
    for (int i = 0; i < RUNNER_MAX_RUNNERS; i++) {
        if (!s_runner_used[i]) {
            slot = i;
            break;
        }
        if (now - s_runners[i].last_seen_at > RUNNER_STALE_SECONDS * 5) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&s_lock);
        return -1;
    }
    s_runner_polling[slot] = false;
    runner_info_t* r = &s_runners[slot];
    memset(r, 0, sizeof(*r));
    gen_id("rnr", r->runner_id, sizeof(r->runner_id));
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
    s_runner_used[slot] = true;
    snprintf(out_runner_id, id_cap, "%s", r->runner_id);
    pthread_mutex_unlock(&s_lock);
    return 0;
}

csilk_json_t*
runner_broker_list_for_user(int64_t user_id)
{
    csilk_json_t* arr = csilk_json_array();
    int64_t       now = (int64_t)time(NULL);
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < RUNNER_MAX_RUNNERS; i++) {
        if (!s_runner_used[i] || s_runners[i].user_id != user_id) {
            continue;
        }
        bool online = s_runners[i].online && (now - s_runners[i].last_seen_at <= RUNNER_STALE_SECONDS);
        csilk_json_t* obj = csilk_json_object();
        csilk_json_add_string(obj, "runner_id", s_runners[i].runner_id);
        csilk_json_add_string(obj, "name", s_runners[i].name);
        csilk_json_add_string(obj, "hostname", s_runners[i].hostname);
        csilk_json_add_string(obj, "os", s_runners[i].os);
        csilk_json_add_string(obj, "workspace_root", s_runners[i].workspace_root);
        csilk_json_add_string(
            obj, "sandbox_mode", ai_sandbox_mode_to_string(s_runners[i].sandbox_mode));
        csilk_json_add_string(
            obj, "approval_policy", ai_approval_policy_to_string(s_runners[i].approval_policy));
        csilk_json_add_bool(obj, "online", online);
        csilk_json_add_number(obj, "last_seen_at", (double)s_runners[i].last_seen_at);
        csilk_json_array_append(arr, obj);
    }
    pthread_mutex_unlock(&s_lock);
    return arr;
}

int
runner_broker_get(int64_t user_id, const char* runner_id, runner_info_t* out_info)
{
    int64_t now = (int64_t)time(NULL);
    pthread_mutex_lock(&s_lock);
    int idx = find_runner_idx_locked(user_id, runner_id);
    if (idx < 0 || !s_runners[idx].online ||
        (now - s_runners[idx].last_seen_at > RUNNER_STALE_SECONDS)) {
        pthread_mutex_unlock(&s_lock);
        return -1;
    }
    if (out_info) {
        *out_info = s_runners[idx];
    }
    pthread_mutex_unlock(&s_lock);
    return 0;
}

int
runner_broker_unregister(int64_t user_id, const char* runner_id)
{
    pthread_mutex_lock(&s_lock);
    int idx = find_runner_idx_locked(user_id, runner_id);
    if (idx < 0) {
        pthread_mutex_unlock(&s_lock);
        return -1;
    }
    for (int i = 0; i < RUNNER_MAX_JOBS; i++) {
        if (s_jobs[i].in_use && s_jobs[i].user_id == user_id &&
            strcmp(s_jobs[i].runner_id, runner_id) == 0 && !s_jobs[i].completed) {
            s_jobs[i].failed = true;
            s_jobs[i].completed = true;
            s_jobs[i].result_json = strdup("{\"error\":\"runner disconnected\"}");
        }
    }
    s_runner_used[idx] = false;
    s_runner_polling[idx] = false;
    memset(&s_runners[idx], 0, sizeof(s_runners[idx]));
    pthread_cond_broadcast(&s_cond);
    pthread_mutex_unlock(&s_lock);
    return 0;
}

static void
add_ms_to_timespec(struct timespec* ts, int ms)
{
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

int
runner_broker_dispatch_tool(
    int64_t              user_id,
    const char*          runner_id,
    const char*          call_id,
    const char*          tool_name,
    const char*          args_json,
    ai_sandbox_mode_t    requested_sandbox,
    const volatile bool* cancel_token,
    int                  timeout_ms,
    void (*on_chunk)(const char* call_id, const char* stream, const char* chunk, void* udata),
    void (*on_diff)(const char* call_id, const char* path, const char* diff_text, void* udata),
    void*  cb_udata,
    char** out_result_json)
{
    if (!out_result_json) {
        return -1;
    }
    *out_result_json = NULL;
    if (timeout_ms <= 0) {
        timeout_ms = 60000;
    }

    pthread_mutex_lock(&s_lock);
    int ridx = find_runner_idx_locked(user_id, runner_id);
    if (ridx < 0 || !s_runners[ridx].online) {
        pthread_mutex_unlock(&s_lock);
        *out_result_json = strdup("{\"error\":\"runner_offline\",\"reason\":\"paired local runner is offline\"}");
        return -1;
    }
    if (requested_sandbox > s_runners[ridx].sandbox_mode) {
        pthread_mutex_unlock(&s_lock);
        *out_result_json = strdup(
            "{\"error\":\"sandbox_escalation_denied\",\"reason\":\"requested sandbox_mode exceeds runner registered ceiling\"}");
        return -1;
    }
    int jslot = -1;
    for (int i = 0; i < RUNNER_MAX_JOBS; i++) {
        if (!s_jobs[i].in_use) {
            jslot = i;
            break;
        }
    }
    if (jslot < 0) {
        pthread_mutex_unlock(&s_lock);
        *out_result_json = strdup("{\"error\":\"runner_queue_full\"}");
        return -1;
    }
    runner_job_t* j = &s_jobs[jslot];
    memset(j, 0, sizeof(*j));
    j->in_use = true;
    gen_id("job", j->job_id, sizeof(j->job_id));
    snprintf(j->runner_id, sizeof(j->runner_id), "%s", runner_id);
    j->user_id = user_id;
    snprintf(j->call_id, sizeof(j->call_id), "%s", call_id ? call_id : "");
    snprintf(j->tool_name, sizeof(j->tool_name), "%s", tool_name ? tool_name : "");
    j->args_json = strdup(args_json ? args_json : "{}");
    j->created_at = (int64_t)time(NULL);
    pthread_cond_broadcast(&s_cond);

    struct timespec end_ts;
    clock_gettime(CLOCK_REALTIME, &end_ts);
    add_ms_to_timespec(&end_ts, timeout_ms);

    int rc = 0;
    char* out_text = NULL;
    char* d_path = NULL;
    char* d_text = NULL;

    for (;;) {
        if (j->completed) {
            *out_result_json = j->result_json ? strdup(j->result_json) : strdup("{\"error\":\"empty runner result\"}");
            out_text = j->output_text ? strdup(j->output_text) : NULL;
            d_path = j->diff_path ? strdup(j->diff_path) : NULL;
            d_text = j->diff_text ? strdup(j->diff_text) : NULL;
            rc = j->failed ? -1 : 0;
            break;
        }
        if (s_shutdown || (cancel_token && *cancel_token) || mf_sse_async_current_is_closed()) {
            *out_result_json = strdup("{\"error\":\"cancelled\"}");
            rc = -1;
            break;
        }
        struct timespec now_ts;
        clock_gettime(CLOCK_REALTIME, &now_ts);
        if (now_ts.tv_sec > end_ts.tv_sec ||
            (now_ts.tv_sec == end_ts.tv_sec && now_ts.tv_nsec >= end_ts.tv_nsec)) {
            *out_result_json = strdup("{\"error\":\"runner_timeout\",\"reason\":\"local runner did not respond in time\"}");
            rc = -1;
            break;
        }
        struct timespec wait_ts = now_ts;
        add_ms_to_timespec(&wait_ts, 50);
        pthread_cond_timedwait(&s_cond, &s_lock, &wait_ts);
    }

    free_job_slot_locked(j);
    pthread_mutex_unlock(&s_lock);

    if (on_chunk && out_text && out_text[0]) {
        on_chunk(call_id, "stdout", out_text, cb_udata);
    }
    if (on_diff && d_text && d_text[0]) {
        on_diff(call_id, d_path ? d_path : "", d_text, cb_udata);
    }
    free(out_text);
    free(d_path);
    free(d_text);
    return rc;
}

int
runner_broker_poll_job(int64_t     user_id,
                       const char* runner_id,
                       int         wait_ms,
                       char**      out_job_json)
{
    if (out_job_json) {
        *out_job_json = NULL;
    }
    if (wait_ms < 0) {
        wait_ms = 0;
    }
    if (wait_ms > RUNNER_MAX_POLL_MS) {
        wait_ms = RUNNER_MAX_POLL_MS;
    }

    struct timespec end_ts;
    clock_gettime(CLOCK_REALTIME, &end_ts);
    add_ms_to_timespec(&end_ts, wait_ms);

    pthread_mutex_lock(&s_lock);
    int ridx = find_runner_idx_locked(user_id, runner_id);
    if (ridx < 0) {
        pthread_mutex_unlock(&s_lock);
        return -1;
    }
    s_runners[ridx].last_seen_at = (int64_t)time(NULL);
    s_runners[ridx].online = true;

    /* Fast path: immediately claim a ready job without entering long-poll wait. */
    for (int i = 0; i < RUNNER_MAX_JOBS; i++) {
        if (s_jobs[i].in_use && !s_jobs[i].claimed && !s_jobs[i].completed &&
            s_jobs[i].user_id == user_id && strcmp(s_jobs[i].runner_id, runner_id) == 0) {
            s_jobs[i].claimed = true;
            csilk_json_t* job_obj = csilk_json_object();
            csilk_json_add_string(job_obj, "job_id", s_jobs[i].job_id);
            csilk_json_add_string(job_obj, "call_id", s_jobs[i].call_id);
            csilk_json_add_string(job_obj, "tool_name", s_jobs[i].tool_name);
            csilk_json_add_string(
                job_obj, "arguments", s_jobs[i].args_json ? s_jobs[i].args_json : "{}");
            size_t len = 0;
            char*  s = csilk_json_serialize(job_obj, &len);
            csilk_json_free(job_obj);
            if (out_job_json) {
                *out_job_json = s;
            } else {
                free(s);
            }
            s_runners[ridx].last_seen_at = (int64_t)time(NULL);
            pthread_mutex_unlock(&s_lock);
            return 0;
        }
    }

    if (wait_ms == 0 || s_shutdown) {
        int rc = s_shutdown ? -1 : 0;
        pthread_mutex_unlock(&s_lock);
        return rc;
    }

    if (s_runner_polling[ridx] ||
        (s_max_concurrent_polls > 0 && s_active_polls >= s_max_concurrent_polls)) {
        s_runners[ridx].last_seen_at = (int64_t)time(NULL);
        pthread_mutex_unlock(&s_lock);
        return 0;
    }

    int  poll_slot = ridx;
    char poll_rid[64];
    snprintf(poll_rid, sizeof(poll_rid), "%s", runner_id);
    s_runner_polling[poll_slot] = true;
    s_active_polls++;

    int poll_rc = 0;
    for (;;) {
        if (s_shutdown) {
            poll_rc = -1;
            break;
        }
        ridx = find_runner_idx_locked(user_id, runner_id);
        if (ridx < 0) {
            poll_rc = -1;
            break;
        }
        bool found_job = false;
        for (int i = 0; i < RUNNER_MAX_JOBS; i++) {
            if (s_jobs[i].in_use && !s_jobs[i].claimed && !s_jobs[i].completed &&
                s_jobs[i].user_id == user_id && strcmp(s_jobs[i].runner_id, runner_id) == 0) {
                s_jobs[i].claimed = true;
                csilk_json_t* job_obj = csilk_json_object();
                csilk_json_add_string(job_obj, "job_id", s_jobs[i].job_id);
                csilk_json_add_string(job_obj, "call_id", s_jobs[i].call_id);
                csilk_json_add_string(job_obj, "tool_name", s_jobs[i].tool_name);
                csilk_json_add_string(
                    job_obj, "arguments", s_jobs[i].args_json ? s_jobs[i].args_json : "{}");
                size_t len = 0;
                char*  s = csilk_json_serialize(job_obj, &len);
                csilk_json_free(job_obj);
                if (out_job_json) {
                    *out_job_json = s;
                } else {
                    free(s);
                }
                s_runners[ridx].last_seen_at = (int64_t)time(NULL);
                found_job = true;
                break;
            }
        }
        if (found_job) {
            break;
        }
        struct timespec now_ts;
        clock_gettime(CLOCK_REALTIME, &now_ts);
        if (now_ts.tv_sec > end_ts.tv_sec ||
            (now_ts.tv_sec == end_ts.tv_sec && now_ts.tv_nsec >= end_ts.tv_nsec)) {
            s_runners[ridx].last_seen_at = (int64_t)time(NULL);
            break;
        }
        pthread_cond_timedwait(&s_cond, &s_lock, &end_ts);
    }

    if (s_active_polls > 0) {
        s_active_polls--;
    }
    if (!s_runner_used[poll_slot] || strcmp(s_runners[poll_slot].runner_id, poll_rid) == 0) {
        s_runner_polling[poll_slot] = false;
    }
    pthread_mutex_unlock(&s_lock);
    return poll_rc;
}

int
runner_broker_complete_job(int64_t     user_id,
                           const char* runner_id,
                           const char* job_id,
                           const char* result_json,
                           const char* output_text,
                           const char* diff_path,
                           const char* diff_text)
{
    if (!job_id || !job_id[0]) {
        return -1;
    }
    pthread_mutex_lock(&s_lock);
    int ridx = find_runner_idx_locked(user_id, runner_id);
    if (ridx >= 0) {
        s_runners[ridx].last_seen_at = (int64_t)time(NULL);
    }
    for (int i = 0; i < RUNNER_MAX_JOBS; i++) {
        if (s_jobs[i].in_use && s_jobs[i].user_id == user_id &&
            strcmp(s_jobs[i].runner_id, runner_id) == 0 && strcmp(s_jobs[i].job_id, job_id) == 0) {
            free(s_jobs[i].result_json);
            s_jobs[i].result_json = strdup(result_json ? result_json : "{}");
            if (output_text && output_text[0]) {
                free(s_jobs[i].output_text);
                s_jobs[i].output_text = strdup(output_text);
            }
            if (diff_path && diff_path[0]) {
                free(s_jobs[i].diff_path);
                s_jobs[i].diff_path = strdup(diff_path);
            }
            if (diff_text && diff_text[0]) {
                free(s_jobs[i].diff_text);
                s_jobs[i].diff_text = strdup(diff_text);
            }
            s_jobs[i].completed = true;
            pthread_cond_broadcast(&s_cond);
            pthread_mutex_unlock(&s_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&s_lock);
    return -1;
}

int
runner_approval_wait(int64_t                      user_id,
                     int64_t                      session_id,
                     const ai_approval_request_t* req,
                     const volatile bool*         cancel_token,
                     int                          timeout_ms,
                     ai_approval_decision_t*      out_decision,
                     char*                        out_feedback,
                     size_t                       feedback_cap)
{
    if (!req || !out_decision) {
        return -1;
    }
    *out_decision = AI_APPROVAL_DENY;
    if (timeout_ms <= 0) {
        timeout_ms = 120000;
    }

    pthread_mutex_lock(&s_lock);
    int slot = -1;
    for (int i = 0; i < RUNNER_MAX_APPROVALS; i++) {
        if (!s_approvals[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&s_lock);
        return -1;
    }
    cloud_approval_t* a = &s_approvals[slot];
    memset(a, 0, sizeof(*a));
    a->in_use = true;
    a->user_id = user_id;
    a->session_id = session_id;
    snprintf(a->request_id, sizeof(a->request_id), "%s", req->request_id);

    struct timespec end_ts;
    clock_gettime(CLOCK_REALTIME, &end_ts);
    add_ms_to_timespec(&end_ts, timeout_ms);

    for (;;) {
        if (a->resolved) {
            *out_decision = a->decision;
            if (out_feedback && feedback_cap > 0) {
                snprintf(out_feedback, feedback_cap, "%s", a->feedback);
            }
            break;
        }
        if (s_shutdown || (cancel_token && *cancel_token) || mf_sse_async_current_is_closed()) {
            *out_decision = AI_APPROVAL_DENY;
            if (out_feedback && feedback_cap > 0) {
                snprintf(out_feedback, feedback_cap, "Cancelled");
            }
            break;
        }
        struct timespec now_ts;
        clock_gettime(CLOCK_REALTIME, &now_ts);
        if (now_ts.tv_sec > end_ts.tv_sec ||
            (now_ts.tv_sec == end_ts.tv_sec && now_ts.tv_nsec >= end_ts.tv_nsec)) {
            *out_decision = AI_APPROVAL_DENY;
            if (out_feedback && feedback_cap > 0) {
                snprintf(out_feedback, feedback_cap, "Approval request timed out");
            }
            break;
        }
        struct timespec wait_ts = now_ts;
        add_ms_to_timespec(&wait_ts, 50);
        pthread_cond_timedwait(&s_cond, &s_lock, &wait_ts);
    }

    memset(a, 0, sizeof(*a));
    pthread_mutex_unlock(&s_lock);
    return 0;
}

int
runner_approval_respond(int64_t                user_id,
                        const char*            request_id,
                        ai_approval_decision_t decision,
                        const char*            feedback)
{
    if (!request_id || !request_id[0]) {
        return -1;
    }
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < RUNNER_MAX_APPROVALS; i++) {
        if (s_approvals[i].in_use && s_approvals[i].user_id == user_id &&
            strcmp(s_approvals[i].request_id, request_id) == 0) {
            s_approvals[i].decision = decision;
            if (feedback && feedback[0]) {
                snprintf(
                    s_approvals[i].feedback, sizeof(s_approvals[i].feedback), "%s", feedback);
            }
            s_approvals[i].resolved = true;
            pthread_cond_broadcast(&s_cond);
            pthread_mutex_unlock(&s_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&s_lock);
    return -1;
}

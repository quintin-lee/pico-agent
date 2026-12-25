#include "services/ai/runner/runner_broker_priv.h"
#include "common/sse_async.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

    pthread_mutex_lock(&runner_broker_priv_lock);
    int ridx = runner_broker_priv_find_runner_idx_locked(user_id, runner_id);
    int64_t now_sec = (int64_t)time(NULL);
    if (ridx < 0 || !runner_broker_priv_runners[ridx].online ||
        (runner_broker_priv_runners[ridx].last_seen_at > 0 &&
         now_sec - runner_broker_priv_runners[ridx].last_seen_at > RUNNER_STALE_SECONDS)) {
        if (ridx >= 0) {
            runner_broker_priv_runners[ridx].online = false;
        }
        pthread_mutex_unlock(&runner_broker_priv_lock);
        *out_result_json = strdup("{\"error\":\"runner_offline\",\"reason\":\"paired local runner is offline\"}");
        return -1;
    }
    if (requested_sandbox > runner_broker_priv_runners[ridx].sandbox_mode) {
        pthread_mutex_unlock(&runner_broker_priv_lock);
        *out_result_json = strdup(
            "{\"error\":\"sandbox_escalation_denied\",\"reason\":\"requested sandbox_mode exceeds runner registered ceiling\"}");
        return -1;
    }
    int jslot = -1;
    for (int i = 0; i < RUNNER_MAX_JOBS; i++) {
        if (!runner_broker_priv_jobs[i].in_use) {
            jslot = i;
            break;
        }
    }
    if (jslot < 0) {
        pthread_mutex_unlock(&runner_broker_priv_lock);
        *out_result_json = strdup("{\"error\":\"runner_queue_full\"}");
        return -1;
    }
    runner_job_t* j = &runner_broker_priv_jobs[jslot];
    memset(j, 0, sizeof(*j));
    j->in_use = true;
    runner_broker_priv_gen_id("job", j->job_id, sizeof(j->job_id));
    snprintf(j->runner_id, sizeof(j->runner_id), "%s", runner_id);
    j->user_id = user_id;
    snprintf(j->call_id, sizeof(j->call_id), "%s", call_id ? call_id : "");
    snprintf(j->tool_name, sizeof(j->tool_name), "%s", tool_name ? tool_name : "");
    j->args_json = strdup(args_json ? args_json : "{}");
    j->requested_sandbox = requested_sandbox;
    j->created_at = (int64_t)time(NULL);
    pthread_cond_broadcast(&runner_broker_priv_cond);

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
        if (runner_broker_priv_shutdown || (cancel_token && *cancel_token) ||
            mf_sse_async_current_is_closed()) {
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
        pthread_cond_timedwait(&runner_broker_priv_cond, &runner_broker_priv_lock, &wait_ts);
    }

    runner_broker_priv_free_job_slot_locked(j);
    pthread_mutex_unlock(&runner_broker_priv_lock);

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

    pthread_mutex_lock(&runner_broker_priv_lock);
    int ridx = runner_broker_priv_find_runner_idx_locked(user_id, runner_id);
    if (ridx < 0) {
        pthread_mutex_unlock(&runner_broker_priv_lock);
        return -1;
    }
    runner_broker_priv_runners[ridx].last_seen_at = (int64_t)time(NULL);
    runner_broker_priv_runners[ridx].online = true;

    /* Fast path: immediately claim a ready job without entering long-poll wait. */
    for (int i = 0; i < RUNNER_MAX_JOBS; i++) {
        if (runner_broker_priv_jobs[i].in_use && !runner_broker_priv_jobs[i].claimed &&
            !runner_broker_priv_jobs[i].completed &&
            runner_broker_priv_jobs[i].user_id == user_id &&
            strcmp(runner_broker_priv_jobs[i].runner_id, runner_id) == 0) {
            runner_broker_priv_jobs[i].claimed = true;
            csilk_json_t* job_obj = csilk_json_object();
            csilk_json_add_string(job_obj, "job_id", runner_broker_priv_jobs[i].job_id);
            csilk_json_add_string(job_obj, "call_id", runner_broker_priv_jobs[i].call_id);
            csilk_json_add_string(job_obj, "tool_name", runner_broker_priv_jobs[i].tool_name);
            csilk_json_add_string(
                job_obj,
                "requested_sandbox",
                ai_sandbox_mode_to_string(runner_broker_priv_jobs[i].requested_sandbox));
            csilk_json_add_string(
                job_obj,
                "arguments",
                runner_broker_priv_jobs[i].args_json ? runner_broker_priv_jobs[i].args_json : "{}");
            size_t len = 0;
            char*  s = csilk_json_serialize(job_obj, &len);
            csilk_json_free(job_obj);
            if (out_job_json) {
                *out_job_json = s;
            } else {
                free(s);
            }
            runner_broker_priv_runners[ridx].last_seen_at = (int64_t)time(NULL);
            pthread_mutex_unlock(&runner_broker_priv_lock);
            return 0;
        }
    }

    if (wait_ms == 0 || runner_broker_priv_shutdown) {
        int rc = runner_broker_priv_shutdown ? -1 : 0;
        pthread_mutex_unlock(&runner_broker_priv_lock);
        return rc;
    }

    if (runner_broker_priv_runner_polling[ridx] ||
        (runner_broker_priv_max_concurrent_polls > 0 &&
         runner_broker_priv_active_polls >= runner_broker_priv_max_concurrent_polls)) {
        runner_broker_priv_runners[ridx].last_seen_at = (int64_t)time(NULL);
        pthread_mutex_unlock(&runner_broker_priv_lock);
        return 0;
    }

    int  poll_slot = ridx;
    char poll_rid[64];
    snprintf(poll_rid, sizeof(poll_rid), "%s", runner_id);
    runner_broker_priv_runner_polling[poll_slot] = true;
    runner_broker_priv_active_polls++;

    int poll_rc = 0;
    for (;;) {
        if (runner_broker_priv_shutdown) {
            poll_rc = -1;
            break;
        }
        ridx = runner_broker_priv_find_runner_idx_locked(user_id, runner_id);
        if (ridx < 0) {
            poll_rc = -1;
            break;
        }
        bool found_job = false;
        for (int i = 0; i < RUNNER_MAX_JOBS; i++) {
            if (runner_broker_priv_jobs[i].in_use && !runner_broker_priv_jobs[i].claimed &&
                !runner_broker_priv_jobs[i].completed &&
                runner_broker_priv_jobs[i].user_id == user_id &&
                strcmp(runner_broker_priv_jobs[i].runner_id, runner_id) == 0) {
                runner_broker_priv_jobs[i].claimed = true;
                csilk_json_t* job_obj = csilk_json_object();
                csilk_json_add_string(job_obj, "job_id", runner_broker_priv_jobs[i].job_id);
                csilk_json_add_string(job_obj, "call_id", runner_broker_priv_jobs[i].call_id);
                csilk_json_add_string(job_obj, "tool_name", runner_broker_priv_jobs[i].tool_name);
                csilk_json_add_string(
                    job_obj,
                    "arguments",
                    runner_broker_priv_jobs[i].args_json ? runner_broker_priv_jobs[i].args_json
                                                         : "{}");
                size_t len = 0;
                char*  s = csilk_json_serialize(job_obj, &len);
                csilk_json_free(job_obj);
                if (out_job_json) {
                    *out_job_json = s;
                } else {
                    free(s);
                }
                runner_broker_priv_runners[ridx].last_seen_at = (int64_t)time(NULL);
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
            runner_broker_priv_runners[ridx].last_seen_at = (int64_t)time(NULL);
            break;
        }
        pthread_cond_timedwait(&runner_broker_priv_cond, &runner_broker_priv_lock, &end_ts);
    }

    if (runner_broker_priv_active_polls > 0) {
        runner_broker_priv_active_polls--;
    }
    if (!runner_broker_priv_runner_used[poll_slot] ||
        strcmp(runner_broker_priv_runners[poll_slot].runner_id, poll_rid) == 0) {
        runner_broker_priv_runner_polling[poll_slot] = false;
    }
    pthread_mutex_unlock(&runner_broker_priv_lock);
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
    pthread_mutex_lock(&runner_broker_priv_lock);
    int ridx = runner_broker_priv_find_runner_idx_locked(user_id, runner_id);
    if (ridx >= 0) {
        runner_broker_priv_runners[ridx].last_seen_at = (int64_t)time(NULL);
    }
    for (int i = 0; i < RUNNER_MAX_JOBS; i++) {
        if (runner_broker_priv_jobs[i].in_use && runner_broker_priv_jobs[i].user_id == user_id &&
            strcmp(runner_broker_priv_jobs[i].runner_id, runner_id) == 0 &&
            strcmp(runner_broker_priv_jobs[i].job_id, job_id) == 0) {
            free(runner_broker_priv_jobs[i].result_json);
            runner_broker_priv_jobs[i].result_json = strdup(result_json ? result_json : "{}");
            if (output_text && output_text[0]) {
                free(runner_broker_priv_jobs[i].output_text);
                runner_broker_priv_jobs[i].output_text = strdup(output_text);
            }
            if (diff_path && diff_path[0]) {
                free(runner_broker_priv_jobs[i].diff_path);
                runner_broker_priv_jobs[i].diff_path = strdup(diff_path);
            }
            if (diff_text && diff_text[0]) {
                free(runner_broker_priv_jobs[i].diff_text);
                runner_broker_priv_jobs[i].diff_text = strdup(diff_text);
            }
            runner_broker_priv_jobs[i].completed = true;
            pthread_cond_broadcast(&runner_broker_priv_cond);
            pthread_mutex_unlock(&runner_broker_priv_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&runner_broker_priv_lock);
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

    pthread_mutex_lock(&runner_broker_priv_lock);
    int slot = -1;
    for (int i = 0; i < RUNNER_MAX_APPROVALS; i++) {
        if (!runner_broker_priv_approvals[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&runner_broker_priv_lock);
        return -1;
    }
    cloud_approval_t* a = &runner_broker_priv_approvals[slot];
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
        if (runner_broker_priv_shutdown || (cancel_token && *cancel_token) ||
            mf_sse_async_current_is_closed()) {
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
        pthread_cond_timedwait(&runner_broker_priv_cond, &runner_broker_priv_lock, &wait_ts);
    }

    memset(a, 0, sizeof(*a));
    pthread_mutex_unlock(&runner_broker_priv_lock);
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
    pthread_mutex_lock(&runner_broker_priv_lock);
    for (int i = 0; i < RUNNER_MAX_APPROVALS; i++) {
        if (runner_broker_priv_approvals[i].in_use &&
            runner_broker_priv_approvals[i].user_id == user_id &&
            strcmp(runner_broker_priv_approvals[i].request_id, request_id) == 0) {
            runner_broker_priv_approvals[i].decision = decision;
            if (feedback && feedback[0]) {
                snprintf(runner_broker_priv_approvals[i].feedback,
                         sizeof(runner_broker_priv_approvals[i].feedback),
                         "%s",
                         feedback);
            }
            runner_broker_priv_approvals[i].resolved = true;
            pthread_cond_broadcast(&runner_broker_priv_cond);
            pthread_mutex_unlock(&runner_broker_priv_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&runner_broker_priv_lock);
    return -1;
}

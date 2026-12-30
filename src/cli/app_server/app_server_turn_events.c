#include "cli/app_server/app_server_priv.h"
#include "services/ai/coding/compact/coding_compact.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
job_acc_append(app_srv_turn_job_t* job, const char* chunk)
{
    if (!job || !chunk) {
        return;
    }
    size_t clen = strlen(chunk);
    if (job->acc_len + clen + 1 > job->acc_cap) {
        size_t ncap = job->acc_cap == 0 ? (clen + 1024) : (job->acc_cap * 2 + clen);
        char*  nb = (char*)realloc(job->accumulated, ncap);
        if (!nb) {
            return;
        }
        job->accumulated = nb;
        job->acc_cap = ncap;
    }
    memcpy(job->accumulated + job->acc_len, chunk, clen);
    job->acc_len += clen;
    job->accumulated[job->acc_len] = '\0';
}

static void
srv_on_text_chunk(const char* chunk, void* udata)
{
    app_srv_turn_job_t* job = (app_srv_turn_job_t*)udata;
    job_acc_append(job, chunk);
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "content", chunk ? chunk : "");
    app_srv_send_notification(job->srv, "turn/delta", p);
}

static void
srv_on_thinking_chunk(const char* chunk, void* udata)
{
    app_srv_turn_job_t* job = (app_srv_turn_job_t*)udata;
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "content", chunk ? chunk : "");
    app_srv_send_notification(job->srv, "turn/thinking", p);
}

static void
srv_on_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    app_srv_turn_job_t* job = (app_srv_turn_job_t*)udata;
    if (name && strcmp(name, "apply_patch") == 0 && args_json && args_json[0]) {
        pthread_mutex_lock(&job->srv->state_lock);
        pico_undo_snapshot_apply_patch_args(&job->srv->undo_stack, job->workspace_root, args_json);
        pthread_mutex_unlock(&job->srv->state_lock);
    }
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "id", id ? id : "");
    csilk_json_add_string(p, "name", name ? name : "");
    csilk_json_add_string(p, "arguments", args_json ? args_json : "{}");
    app_srv_send_notification(job->srv, "tool/call", p);

    if (name && (strcmp(name, "shell_exec") == 0 || strcmp(name, "shell_command") == 0 ||
                 strcmp(name, "exec_command") == 0)) {
        coding_git_intent_pending_t pending;
        if (coding_git_intent_shell_call(id ? id : "", name, args_json ? args_json : "{}", &pending) &&
            pending.intent != CODING_GIT_INTENT_NONE) {
            job->pending_git = pending;
        }
    }
}

static void
srv_on_tool_output_chunk(const char* call_id, const char* stream, const char* chunk, void* udata)
{
    app_srv_turn_job_t* job = (app_srv_turn_job_t*)udata;
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "tool_call_id", call_id ? call_id : "");
    csilk_json_add_string(p, "stream", stream ? stream : "stdout");
    csilk_json_add_string(p, "chunk", chunk ? chunk : "");
    app_srv_send_notification(job->srv, "tool/output", p);
}

static void
srv_on_file_diff(const char* call_id, const char* path, const char* diff_text, void* udata)
{
    app_srv_turn_job_t* job = (app_srv_turn_job_t*)udata;
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "tool_call_id", call_id ? call_id : "");
    csilk_json_add_string(p, "path", path ? path : "");
    csilk_json_add_string(p, "diff", diff_text ? diff_text : "");
    app_srv_send_notification(job->srv, "tool/diff", p);
}

static void
srv_on_compact(const char* trigger,
               const char* strategy,
               size_t      messages_compacted,
               size_t      tokens_before,
               size_t      tokens_after,
               const char* summary,
               void*       udata)
{
    app_srv_turn_job_t*   job = (app_srv_turn_job_t*)udata;
    app_server_t* srv = job->srv;
    pthread_mutex_lock(&srv->state_lock);
    srv->compact_count++;
    if (strategy && strcmp(strategy, "micro") == 0) {
        srv->last_prompt_tokens =
            coding_compact_adjust_prompt_tokens(srv->last_prompt_tokens, tokens_before, tokens_after);
    } else {
        srv->last_prompt_tokens = 0;
    }
    pthread_mutex_unlock(&srv->state_lock);
    app_srv_emit_session_compacted(srv, job->session_id, trigger, strategy, messages_compacted, tokens_before, tokens_after, summary);
}

static void
srv_on_plan_update(const char* call_id, const char* plan_json, void* udata)
{
    app_srv_turn_job_t* job = (app_srv_turn_job_t*)udata;
    if (plan_json && plan_json[0]) {
        pthread_mutex_lock(&job->srv->state_lock);
        snprintf(job->srv->active_plan_json, sizeof(job->srv->active_plan_json), "%s", plan_json);
        pthread_mutex_unlock(&job->srv->state_lock);
    }
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "tool_call_id", call_id ? call_id : "");
    csilk_json_t* parsed = (plan_json && plan_json[0]) ? csilk_json_parse(plan_json) : NULL;
    if (parsed) {
        csilk_json_add_object(p, "plan", parsed);
    } else {
        csilk_json_add_string(p, "plan", plan_json ? plan_json : "{}");
    }
    app_srv_send_notification(job->srv, "plan/updated", p);
}

static void
srv_on_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    app_srv_turn_job_t* job = (app_srv_turn_job_t*)udata;
    if (name && strcmp(name, "apply_patch") == 0 && result_json && result_json[0]) {
        csilk_json_t* res = csilk_json_parse(result_json);
        if (res && csilk_json_as_bool(csilk_json_get(res, "ok"), false)) {
            job->had_patch_success = true;
        }
        csilk_json_free(res);
    }
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "tool_call_id", id ? id : "");
    csilk_json_add_string(p, "name", name ? name : "");
    csilk_json_add_string(p, "result", result_json ? result_json : "{}");
    app_srv_send_notification(job->srv, "tool/result", p);

    if (coding_git_intent_shell_result_related(name) && job->pending_git.intent != CODING_GIT_INTENT_NONE) {
        bool same_call = id && id[0] && job->pending_git.call_id[0] &&
                         strcmp(id, job->pending_git.call_id) == 0;
        bool continuation = name && (strcmp(name, "write_stdin") == 0 ||
                                     strcmp(name, "shell_poll") == 0);
        if (same_call || continuation) {
            bool running = coding_git_intent_result_running(result_json);
            if (!running) {
                csilk_json_t* gp = csilk_json_object();
                csilk_json_add_string(gp, "session_id", job->session_id);
                csilk_json_add_string(gp, "intent", coding_git_intent_name(job->pending_git.intent));
                csilk_json_add_bool(gp, "needs_fetch",
                                    coding_git_intent_needs_fetch(job->pending_git.intent));
                app_srv_send_notification(job->srv, "git/refresh", gp);
                memset(&job->pending_git, 0, sizeof(job->pending_git));
            }
        }
    }
}

static int
srv_on_approval_request(const ai_approval_request_t* req,
                        ai_approval_decision_t*      out_decision,
                        char*                        out_feedback,
                        size_t                       feedback_cap,
                        void*                        udata)
{
    app_srv_turn_job_t*   job = (app_srv_turn_job_t*)udata;
    app_server_t* srv = job->srv;

    pthread_mutex_lock(&srv->state_lock);
    int slot = -1;
    for (int i = 0; i < APP_MAX_PENDING_APPROVALS; i++) {
        if (!srv->approvals[i].active) {
            slot = i;
            memset(&srv->approvals[i], 0, sizeof(srv->approvals[i]));
            srv->approvals[i].active = true;
            snprintf(srv->approvals[i].request_id,
                     sizeof(srv->approvals[i].request_id),
                     "%s",
                     req->request_id);
            break;
        }
    }
    pthread_mutex_unlock(&srv->state_lock);

    if (slot < 0) {
        *out_decision = AI_APPROVAL_DENY;
        return 0;
    }

    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "request_id", req->request_id);
    csilk_json_add_string(p, "tool_name", req->tool_name);
    csilk_json_add_string(p, "summary", req->summary);
    csilk_json_add_string(p, "command", req->command);
    csilk_json_add_string(p, "path", req->path);
    csilk_json_add_string(p, "reason", req->reason);
    csilk_json_add_string(p, "diff_preview", req->diff_preview);
    app_srv_send_notification(srv, "approval/request", p);

    *out_decision = AI_APPROVAL_DENY;
    pthread_mutex_lock(&srv->state_lock);
    for (;;) {
        if (srv->approvals[slot].resolved) {
            *out_decision = srv->approvals[slot].decision;
            if (out_feedback && feedback_cap > 0) {
                snprintf(out_feedback, feedback_cap, "%s", srv->approvals[slot].feedback);
            }
            break;
        }
        if (srv->turn_cancel || srv->shutdown_requested) {
            *out_decision = AI_APPROVAL_DENY;
            if (out_feedback && feedback_cap > 0) {
                snprintf(out_feedback, feedback_cap, "Cancelled");
            }
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&srv->approval_cond, &srv->state_lock, &ts);
    }
    srv->approvals[slot].active = false;
    srv->approvals[slot].resolved = false;
    pthread_mutex_unlock(&srv->state_lock);
    return 0;
}

static bool
srv_on_steer_poll(char* out_msg, size_t cap, void* udata)
{
    app_srv_turn_job_t*   job = (app_srv_turn_job_t*)udata;
    app_server_t* srv = job->srv;
    bool          got = false;
    pthread_mutex_lock(&srv->state_lock);
    if (srv->steer_pending && srv->steer_buf[0]) {
        snprintf(out_msg, cap, "%s", srv->steer_buf);
        srv->steer_buf[0] = '\0';
        srv->steer_pending = false;
        got = true;
    }
    pthread_mutex_unlock(&srv->state_lock);
    if (got) {
        csilk_json_t* p = csilk_json_object();
        csilk_json_add_string(p, "session_id", job->session_id);
        csilk_json_add_string(p, "message", out_msg);
        app_srv_send_notification(srv, "turn/steered", p);
    }
    return got;
}

static int
srv_on_user_input_request(const char* call_id,
                          const char* questions_json,
                          char*       out_answers_json,
                          size_t      answers_cap,
                          void*       udata)
{
    app_srv_turn_job_t*   job = (app_srv_turn_job_t*)udata;
    app_server_t* srv = job->srv;
    char          req_id[64];
    snprintf(req_id, sizeof(req_id), "inp_%lld_%.32s", (long long)time(NULL), call_id ? call_id : "q");

    pthread_mutex_lock(&srv->state_lock);
    srv->input_active = true;
    srv->input_resolved = false;
    srv->input_cancelled = false;
    srv->input_answers_json[0] = '\0';
    snprintf(srv->input_request_id, sizeof(srv->input_request_id), "%s", req_id);
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "request_id", req_id);
    csilk_json_t* parsed = (questions_json && questions_json[0]) ? csilk_json_parse(questions_json) : NULL;
    const csilk_json_t* qarr = parsed ? csilk_json_get_array(parsed, "questions") : NULL;
    if (qarr) {
        csilk_json_t* qcp = csilk_json_copy(qarr);
        csilk_json_add_array(p, "questions", qcp ? qcp : csilk_json_array());
    } else {
        csilk_json_add_array(p, "questions", csilk_json_array());
    }
    csilk_json_free(parsed);
    app_srv_send_notification(srv, "input/request", p);

    int rc = -1;
    pthread_mutex_lock(&srv->state_lock);
    for (;;) {
        if (srv->input_resolved) {
            if (!srv->input_cancelled) {
                snprintf(out_answers_json, answers_cap, "%s", srv->input_answers_json);
                rc = 0;
            }
            break;
        }
        if (srv->turn_cancel || srv->shutdown_requested) {
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&srv->approval_cond, &srv->state_lock, &ts);
    }
    srv->input_active = false;
    srv->input_resolved = false;
    srv->input_cancelled = false;
    pthread_mutex_unlock(&srv->state_lock);
    return rc;
}

static void
srv_on_retry(int attempt, int max_retries, int delay_ms, const char* reason, void* udata)
{
    app_srv_turn_job_t*   job = (app_srv_turn_job_t*)udata;
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_int(p, "attempt", (int64_t)attempt);
    csilk_json_add_int(p, "max_retries", (int64_t)max_retries);
    csilk_json_add_int(p, "delay_ms", (int64_t)delay_ms);
    csilk_json_add_string(p, "reason", reason ? reason : "");
    app_srv_send_notification(job->srv, "turn/retry", p);
}

static void
srv_on_error(const ai_runtime_status_t* status, void* udata)
{
    app_srv_turn_job_t* job = (app_srv_turn_job_t*)udata;
    const char* msg = (status && status->detail[0])
                          ? status->detail
                          : ((status && status->message[0]) ? status->message : "error");
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_int(p, "code", status ? (int64_t)status->code : -1);
    csilk_json_add_string(p, "message", msg);
    app_srv_send_notification(job->srv, "turn/error", p);
}

static void
srv_on_segment(int                       segment_completed,
               int                       max_segments,
               int                       segment_iterations,
               int                       total_iterations,
               const ai_runtime_stats_t* stats,
               void*                     udata)
{
    app_srv_turn_job_t* job = (app_srv_turn_job_t*)udata;
    app_server_t*       srv = job->srv;
    csilk_json_t*       p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_int(p, "segment", segment_completed);
    csilk_json_add_int(p, "max_segments", max_segments);
    csilk_json_add_int(p, "next_segment", segment_completed + 1);
    csilk_json_add_int(p, "segment_iterations", segment_iterations);
    csilk_json_add_int(p, "iterations", total_iterations);
    csilk_json_add_int(p, "total_tokens", stats ? (int64_t)stats->total_tokens : 0);
    csilk_json_add_int(p, "elapsed_ms", stats ? (int64_t)stats->elapsed_ms : 0);
    app_srv_send_notification(srv, "turn/segment", p);
}

static void
srv_on_done(const ai_runtime_stats_t* stats, void* udata)
{
    app_srv_turn_job_t*   job = (app_srv_turn_job_t*)udata;
    app_server_t* srv = job->srv;
    int           last_pt = 0;
    int           ctx_win = 128000;
    size_t        est_tok = 0;
    pthread_mutex_lock(&srv->state_lock);
    if (stats && stats->last_prompt_tokens > 0) {
        srv->last_prompt_tokens = stats->last_prompt_tokens;
    }
    last_pt = srv->last_prompt_tokens;
    ctx_win = coding_compact_resolve_context_window_for_model(
        srv->coding_cfg.context_window,
        job->model[0] ? job->model : srv->coding_cfg.model);
    est_tok = coding_compact_estimate_history_tokens(srv->history);
    pthread_mutex_unlock(&srv->state_lock);
    size_t eff_tok = coding_compact_effective_context_tokens(est_tok, last_pt);
    int    ctx_pct = (int)((eff_tok * 100) / (size_t)ctx_win);
    if (ctx_pct > 100) {
        ctx_pct = 100;
    }

    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "finish_reason", stats ? stats->finish_reason : "stop");
    csilk_json_add_int(p, "iterations", stats ? (int64_t)stats->iterations_done : 0);
    csilk_json_add_int(p, "tool_calls", stats ? (int64_t)stats->tool_calls_count : 0);
    csilk_json_add_int(p, "total_tokens", stats ? (int64_t)stats->total_tokens : 0);
    csilk_json_add_int(p, "prompt_tokens", stats ? (int64_t)stats->prompt_tokens : 0);
    csilk_json_add_int(p, "completion_tokens", stats ? (int64_t)stats->completion_tokens : 0);
    csilk_json_add_int(p, "cached_tokens", stats ? (int64_t)stats->cached_tokens : 0);
    csilk_json_add_int(p, "reasoning_tokens", stats ? (int64_t)stats->reasoning_tokens : 0);
    csilk_json_add_number(p, "cost_usd", stats ? stats->total_cost : 0.0);
    if (stats && stats->last_response_id[0]) {
        csilk_json_add_string(p, "response_id", stats->last_response_id);
    }
    csilk_json_add_int(p, "last_prompt_tokens", last_pt);
    csilk_json_add_int(p, "context_tokens", (int64_t)eff_tok);
    csilk_json_add_int(p, "context_window", ctx_win);
    csilk_json_add_int(p, "context_pct", ctx_pct);
    csilk_json_add_int(p, "elapsed_ms", stats ? (int64_t)stats->elapsed_ms : 0);
    csilk_json_add_int(p, "segments_used", stats ? stats->segments_used : 0);
    csilk_json_add_int(p, "max_segments", pico_coding_task_effective_max_segments(&job->task_limits));
    csilk_json_add_string(p, "budget_reason", stats ? stats->budget_reason : "");
    /* Defer turn/done emission until app_server_turn_priv_worker_thread finishes Stop hooks,
     * persists history, and clears srv->turn_running. */
    csilk_json_free(job->done_payload);
    job->done_payload = p;
}

void
app_srv_fill_turn_callbacks(ai_runtime_callbacks_t* out_cbs)
{
    if (!out_cbs) {
        return;
    }
    *out_cbs = (ai_runtime_callbacks_t){
        .on_text_chunk = srv_on_text_chunk,
        .on_thinking_chunk = srv_on_thinking_chunk,
        .on_tool_call = srv_on_tool_call,
        .on_tool_result = srv_on_tool_result,
        .on_error = srv_on_error,
        .on_retry = srv_on_retry,
        .on_done = srv_on_done,
        .on_tool_output_chunk = srv_on_tool_output_chunk,
        .on_approval_request = srv_on_approval_request,
        .on_file_diff = srv_on_file_diff,
        .on_plan_update = srv_on_plan_update,
        .on_user_input_request = srv_on_user_input_request,
        .on_steer_poll = srv_on_steer_poll,
        .on_compact = srv_on_compact,
        .on_segment = srv_on_segment,
    };
}

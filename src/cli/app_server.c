#include "cli/app_server.h"
#include "cli/coding_cli.h"
#include "cli/coding_config.h"
#include "cli/coding_session.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/coding_bg_proc.h"
#include "services/ai/coding/coding_compact.h"
#include "services/ai/coding/coding_context.h"
#include "services/ai/coding/coding_hooks.h"
#include "services/ai/coding/coding_image.h"
#include "services/ai/coding/coding_local_mcp.h"
#include "services/ai/coding/coding_prompts.h"
#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/coding/coding_skills.h"
#include "services/ai/coding/coding_subagent.h"
#include "services/ai/coding/coding_types.h"
#include "services/ai/model/vision.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/web_search_tool.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define APP_MAX_PENDING_APPROVALS 16

typedef struct {
    bool                   active;
    bool                   resolved;
    char                   request_id[64];
    ai_approval_decision_t decision;
    char                   feedback[512];
} pending_approval_t;

typedef struct app_server_s app_server_t;

typedef struct {
    app_server_t* srv;
    char          session_id[64];
    char*         prompt;
    char          image_paths[AI_VISION_MAX_IMAGES][PATH_MAX];
    size_t        image_count;
    char          provider[64];
    char          model[128];
    char          reasoning_effort[16];
    bool          enable_thinking;
    bool          enable_web_search;
    bool          had_patch_success;
    char          workspace_root[PATH_MAX];
    char          extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t        extra_writable_dir_count;
    ai_sandbox_mode_t    sandbox;
    ai_approval_policy_t approval;
    char*         accumulated;
    size_t        acc_len;
    size_t        acc_cap;
} turn_job_t;

struct app_server_s {
    pthread_mutex_t stdout_lock;
    pthread_mutex_t state_lock;
    pthread_cond_t  approval_cond;
    pthread_cond_t  rpc_workers_cond;
    int             active_rpc_workers;

    char                 session_id[64];
    char                 session_title[128];
    char                 workspace_root[PATH_MAX];
    char                 extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t               extra_writable_dir_count;
    char                 profile[64];
    pico_coding_config_t coding_cfg;
    ai_sandbox_mode_t    sandbox;
    ai_approval_policy_t approval;
    bool                 enable_web_search;
    bool                 shutdown_requested;

    bool                 turn_running;
    pthread_t            turn_thread;
    volatile bool        turn_cancel;
    csilk_json_t*        history;
    int                  last_prompt_tokens;
    int                  compact_count;
    char                 active_plan_json[4096];
    pico_undo_stack_t    undo_stack;
    ai_approval_session_cache_t approval_cache;
    pending_approval_t   approvals[APP_MAX_PENDING_APPROVALS];
    char                 steer_buf[4096];
    bool                 steer_pending;
    bool                 input_active;
    bool                 input_resolved;
    bool                 input_cancelled;
    char                 input_request_id[64];
    char                 input_answers_json[4096];
};

static void
write_json_line(app_server_t* srv, csilk_json_t* obj)
{
    size_t len = 0;
    char*  s = csilk_json_serialize(obj, &len);
    if (!s) {
        const csilk_json_t* id_node = obj ? csilk_json_get(obj, "id") : NULL;
        if (id_node) {
            char fallback[256];
            if (csilk_json_is_number(id_node)) {
                snprintf(fallback, sizeof(fallback),
                         "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":-32000,\"message\":\"response serialization failed\"}}\n",
                         (long long)csilk_json_as_int64(id_node, 0));
            } else {
                snprintf(fallback, sizeof(fallback),
                         "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32000,\"message\":\"response serialization failed (payload too large)\"}}\n");
            }
            pthread_mutex_lock(&srv->stdout_lock);
            fputs(fallback, stdout);
            fflush(stdout);
            pthread_mutex_unlock(&srv->stdout_lock);
        }
        return;
    }
    pthread_mutex_lock(&srv->stdout_lock);
    fputs(s, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    pthread_mutex_unlock(&srv->stdout_lock);
    free(s);
}

static void
send_notification(app_server_t* srv, const char* method, csilk_json_t* params)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    csilk_json_add_string(msg, "method", method);
    if (params) {
        csilk_json_add_object(msg, "params", params);
    }
    write_json_line(srv, msg);
    csilk_json_free(msg);
}

static void
send_result_with_id(app_server_t* srv, const csilk_json_t* id_node, csilk_json_t* result)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    if (id_node) {
        if (csilk_json_is_number(id_node)) {
            csilk_json_add_number(msg, "id", csilk_json_number_value(id_node));
        } else if (csilk_json_is_string(id_node)) {
            csilk_json_add_string(msg, "id", csilk_json_string_value(id_node));
        } else {
            csilk_json_add_null(msg, "id");
        }
    } else {
        csilk_json_add_null(msg, "id");
    }
    if (result) {
        csilk_json_add_object(msg, "result", result);
    } else {
        csilk_json_add_object(msg, "result", csilk_json_object());
    }
    write_json_line(srv, msg);
    csilk_json_free(msg);
}

static void
send_error_with_id(app_server_t* srv, const csilk_json_t* id_node, int code, const char* message)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    if (id_node) {
        if (csilk_json_is_number(id_node)) {
            csilk_json_add_number(msg, "id", csilk_json_number_value(id_node));
        } else if (csilk_json_is_string(id_node)) {
            csilk_json_add_string(msg, "id", csilk_json_string_value(id_node));
        } else {
            csilk_json_add_null(msg, "id");
        }
    } else {
        csilk_json_add_null(msg, "id");
    }
    csilk_json_t* err = csilk_json_object();
    csilk_json_add_number(err, "code", (double)code);
    csilk_json_add_string(err, "message", message ? message : "error");
    csilk_json_add_object(msg, "error", err);
    write_json_line(srv, msg);
    csilk_json_free(msg);
}

/* -------------------------------------------------------------------------- */
/* Turn worker callbacks                                                      */
/* -------------------------------------------------------------------------- */

static void
job_acc_append(turn_job_t* job, const char* chunk)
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
    turn_job_t* job = (turn_job_t*)udata;
    job_acc_append(job, chunk);
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "content", chunk ? chunk : "");
    send_notification(job->srv, "turn/delta", p);
}

static void
srv_on_thinking_chunk(const char* chunk, void* udata)
{
    turn_job_t* job = (turn_job_t*)udata;
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "content", chunk ? chunk : "");
    send_notification(job->srv, "turn/thinking", p);
}

static void
srv_on_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    turn_job_t* job = (turn_job_t*)udata;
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
    send_notification(job->srv, "tool/call", p);
}

static void
srv_on_tool_output_chunk(const char* call_id, const char* stream, const char* chunk, void* udata)
{
    turn_job_t* job = (turn_job_t*)udata;
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "tool_call_id", call_id ? call_id : "");
    csilk_json_add_string(p, "stream", stream ? stream : "stdout");
    csilk_json_add_string(p, "chunk", chunk ? chunk : "");
    send_notification(job->srv, "tool/output", p);
}

static void
srv_on_file_diff(const char* call_id, const char* path, const char* diff_text, void* udata)
{
    turn_job_t* job = (turn_job_t*)udata;
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "tool_call_id", call_id ? call_id : "");
    csilk_json_add_string(p, "path", path ? path : "");
    csilk_json_add_string(p, "diff", diff_text ? diff_text : "");
    send_notification(job->srv, "tool/diff", p);
}

static const char*
app_effective_sandbox_backend(ai_sandbox_mode_t sb)
{
    if (sb == AI_SANDBOX_DANGER_FULL_ACCESS) {
        return "danger-full-access";
    }
    if (coding_bwrap_available()) {
        return "bwrap";
    }
    if (coding_landlock_available()) {
        return "landlock";
    }
    return "direct";
}

static void
emit_session_compacted(app_server_t* srv,
                       const char*   session_id,
                       const char*   trigger,
                       const char*   strategy,
                       size_t        msgs_compacted,
                       size_t        tok_before,
                       size_t        tok_after,
                       const char*   summary)
{
    int ctx_win = 128000;
    int last_pt = 0;
    pthread_mutex_lock(&srv->state_lock);
    ctx_win = coding_compact_resolve_context_window_for_model(
        srv->coding_cfg.context_window, srv->coding_cfg.model);
    last_pt = srv->last_prompt_tokens;
    pthread_mutex_unlock(&srv->state_lock);

    size_t eff_tok = coding_compact_effective_context_tokens(tok_after, last_pt);
    int    ctx_pct = (int)((eff_tok * 100) / (size_t)ctx_win);
    if (ctx_pct > 100) {
        ctx_pct = 100;
    }

    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", (session_id && session_id[0]) ? session_id : "default");
    csilk_json_add_string(p, "trigger", (trigger && trigger[0]) ? trigger : "manual");
    csilk_json_add_string(p, "strategy", (strategy && strategy[0]) ? strategy : "heuristic");
    csilk_json_add_number(p, "messages_compacted", (double)msgs_compacted);
    csilk_json_add_number(p, "tokens_before", (double)tok_before);
    csilk_json_add_number(p, "tokens_after", (double)tok_after);
    csilk_json_add_number(p, "context_tokens", (double)eff_tok);
    csilk_json_add_int(p, "context_window", ctx_win);
    csilk_json_add_int(p, "context_pct", ctx_pct);
    if (summary && summary[0]) {
        csilk_json_add_string(p, "summary", summary);
    }
    send_notification(srv, "session/compacted", p);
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
    turn_job_t*   job = (turn_job_t*)udata;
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
    emit_session_compacted(srv, job->session_id, trigger, strategy, messages_compacted, tokens_before, tokens_after, summary);
}

static void
srv_on_plan_update(const char* call_id, const char* plan_json, void* udata)
{
    turn_job_t* job = (turn_job_t*)udata;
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
    send_notification(job->srv, "plan/updated", p);
}

static void
srv_on_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    turn_job_t* job = (turn_job_t*)udata;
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
    send_notification(job->srv, "tool/result", p);
}

static int
srv_on_approval_request(const ai_approval_request_t* req,
                        ai_approval_decision_t*      out_decision,
                        char*                        out_feedback,
                        size_t                       feedback_cap,
                        void*                        udata)
{
    turn_job_t*   job = (turn_job_t*)udata;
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
    send_notification(srv, "approval/request", p);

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
    turn_job_t*   job = (turn_job_t*)udata;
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
        send_notification(srv, "turn/steered", p);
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
    turn_job_t*   job = (turn_job_t*)udata;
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
    send_notification(srv, "input/request", p);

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
    turn_job_t*   job = (turn_job_t*)udata;
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_number(p, "attempt", (double)attempt);
    csilk_json_add_number(p, "max_retries", (double)max_retries);
    csilk_json_add_number(p, "delay_ms", (double)delay_ms);
    csilk_json_add_string(p, "reason", reason ? reason : "");
    send_notification(job->srv, "turn/retry", p);
}

static void
srv_on_error(const ai_runtime_status_t* status, void* udata)
{
    turn_job_t* job = (turn_job_t*)udata;
    const char* msg = (status && status->detail[0])
                          ? status->detail
                          : ((status && status->message[0]) ? status->message : "error");
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_number(p, "code", status ? (double)status->code : -1);
    csilk_json_add_string(p, "message", msg);
    send_notification(job->srv, "turn/error", p);
}

static void
srv_on_done(const ai_runtime_stats_t* stats, void* udata)
{
    turn_job_t*   job = (turn_job_t*)udata;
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
    csilk_json_add_number(p, "iterations", stats ? (double)stats->iterations_done : 0);
    csilk_json_add_number(p, "tool_calls", stats ? (double)stats->tool_calls_count : 0);
    csilk_json_add_number(p, "total_tokens", stats ? (double)stats->total_tokens : 0);
    csilk_json_add_int(p, "last_prompt_tokens", last_pt);
    csilk_json_add_number(p, "context_tokens", (double)eff_tok);
    csilk_json_add_int(p, "context_window", ctx_win);
    csilk_json_add_int(p, "context_pct", ctx_pct);
    csilk_json_add_number(p, "elapsed_ms", stats ? (double)stats->elapsed_ms : 0);
    send_notification(srv, "turn/done", p);
}

static void*
turn_worker_thread(void* arg)
{
    turn_job_t*   job = (turn_job_t*)arg;
    app_server_t* srv = job->srv;

    csilk_json_t* started = csilk_json_object();
    csilk_json_add_string(started, "session_id", job->session_id);
    csilk_json_add_string(started, "workspace_root", job->workspace_root);
    send_notification(srv, "turn/started", started);

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    rctx.user_id = 1;
    rctx.session_id = 0;
    rctx.enable_coding_tools = true;
    rctx.enable_web_search = job->enable_web_search;
    pthread_mutex_lock(&srv->state_lock);
    bool sa_on =
        !srv->coding_cfg.has_subagents_enabled || srv->coding_cfg.subagents_enabled;
    char sa_auto_copy[16];
    snprintf(sa_auto_copy,
             sizeof(sa_auto_copy),
             "%s",
             srv->coding_cfg.has_subagent_auto_mode ? srv->coding_cfg.subagent_auto_mode : "auto");
    int    cfg_cw = srv->coding_cfg.context_window;
    int    cfg_ac_pct = srv->coding_cfg.auto_compact_pct;
    int    cfg_max_turns = srv->coding_cfg.max_turns;
    int    last_pt = srv->last_prompt_tokens;
    char   plan_copy[4096];
    char   touched_copy[2048];
    snprintf(plan_copy, sizeof(plan_copy), "%s", srv->active_plan_json);
    pico_undo_format_touched_files(&srv->undo_stack, touched_copy, sizeof(touched_copy));
    csilk_json_t* pre_hcopy = NULL;
    int ac_th = coding_compact_resolve_threshold_pct(cfg_ac_pct);
    int eff_cw = coding_compact_resolve_context_window_for_model(
        cfg_cw, job->model[0] ? job->model : srv->coding_cfg.model);
    if (ac_th > 0 && srv->history && csilk_json_array_size(srv->history) > 4) {
        size_t est_tok = coding_compact_estimate_history_tokens(srv->history);
        size_t eff_tok = coding_compact_effective_context_tokens(est_tok, last_pt);
        if ((int)((eff_tok * 100) / (size_t)eff_cw) >= ac_th) {
            pre_hcopy = csilk_json_copy(srv->history);
        }
    }
    pthread_mutex_unlock(&srv->state_lock);

    if (pre_hcopy) {
        coding_compact_options_t copts;
        coding_compact_options_init(&copts);
        copts.trigger = CODING_COMPACT_TRIGGER_AUTO;
        copts.provider = job->provider;
        copts.model = job->model;
        copts.workspace_root = job->workspace_root;
        copts.session_id = job->session_id;
        copts.active_plan_json = plan_copy;
        copts.modified_files_summary = touched_copy;
        copts.context_window = eff_cw;
        copts.auto_compact_pct = ac_th;
        copts.keep_min_messages = 4;
        copts.allow_llm = true;
        copts.run_hooks = true;
        copts.cancel_token = &srv->turn_cancel;
        coding_compact_result_t cres;
        if (coding_compact_history(&pre_hcopy, &copts, &cres) == 0 && cres.compacted) {
            pthread_mutex_lock(&srv->state_lock);
            csilk_json_free(srv->history);
            srv->history = pre_hcopy;
            srv->compact_count++;
            srv->last_prompt_tokens = 0;
            pthread_mutex_unlock(&srv->state_lock);
            emit_session_compacted(srv,
                                   job->session_id,
                                   cres.trigger_name,
                                   cres.strategy_name,
                                   cres.messages_compacted,
                                   cres.tokens_before,
                                   cres.tokens_after,
                                   cres.summary);
            pre_hcopy = NULL;
        }
        coding_compact_result_free(&cres);
        csilk_json_free(pre_hcopy);
    }

    rctx.context_window = eff_cw;
    rctx.auto_compact_pct = cfg_ac_pct;
    snprintf(rctx.compact_session_id, sizeof(rctx.compact_session_id), "%s", job->session_id);
    snprintf(rctx.active_plan_json, sizeof(rctx.active_plan_json), "%s", plan_copy);
    if (!sa_on) {
        snprintf(rctx.disallowed_tools,
                 sizeof(rctx.disallowed_tools),
                 "delegate_task,spawn_agent,send_to_agent,wait_agent,list_agents,close_agent");
    }
    snprintf(rctx.subagent_auto_mode, sizeof(rctx.subagent_auto_mode), "%s", sa_auto_copy);
    snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", job->workspace_root);
    for (size_t ei = 0;
         ei < job->extra_writable_dir_count && ei < AI_MAX_EXTRA_WRITABLE_DIRS;
         ei++) {
        snprintf(rctx.extra_writable_dirs[ei],
                 sizeof(rctx.extra_writable_dirs[ei]),
                 "%s",
                 job->extra_writable_dirs[ei]);
    }
    rctx.extra_writable_dir_count = job->extra_writable_dir_count;
    rctx.sandbox_mode = job->sandbox;
    rctx.approval_policy = job->approval;
    rctx.approval_cache = &srv->approval_cache;
    rctx.limits.max_iterations = cfg_max_turns > 0 ? cfg_max_turns : AI_CODING_DEFAULT_MAX_TURNS;
    rctx.limits.token_budget = 0;
    rctx.limits.tool_budget = rctx.limits.max_iterations * 6 > 120 ? rctx.limits.max_iterations * 6 : 120;
    rctx.cancel_token = &srv->turn_cancel;
    if (job->provider[0]) {
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "%s", job->provider);
    }
    if (job->model[0]) {
        snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", job->model);
    }
    if (job->reasoning_effort[0] && strcmp(job->reasoning_effort, "auto") != 0) {
        snprintf(rctx.reasoning_effort, sizeof(rctx.reasoning_effort), "%s", job->reasoning_effort);
    }
    if (job->enable_thinking) {
        rctx.has_enable_thinking = true;
        rctx.enable_thinking = true;
    }

    char  ups_block[512] = {0};
    char* prompt_hook_ctx = NULL;
    if (!coding_hooks_run_user_prompt_submit(job->workspace_root,
                                             job->session_id,
                                             job->prompt,
                                             &prompt_hook_ctx,
                                             ups_block,
                                             sizeof(ups_block))) {
        csilk_json_t* ep = csilk_json_object();
        csilk_json_add_string(ep, "session_id", job->session_id);
        csilk_json_add_string(ep,
                              "message",
                              ups_block[0] ? ups_block : "Prompt blocked by UserPromptSubmit hook");
        send_notification(srv, "turn/error", ep);
        free(prompt_hook_ctx);
        pthread_mutex_lock(&srv->state_lock);
        srv->turn_running = false;
        pthread_mutex_unlock(&srv->state_lock);
        csilk_json_t* dp = csilk_json_object();
        csilk_json_add_string(dp, "session_id", job->session_id);
        csilk_json_add_string(dp, "finish_reason", "blocked_by_hook");
        send_notification(srv, "turn/done", dp);
        ai_runtime_context_free(&rctx);
        free(job->prompt);
        free(job->accumulated);
        free(job);
        return NULL;
    }

    char* image_ctx = NULL;
    if (job->image_count > 0) {
        const char* img_ptrs[AI_VISION_MAX_IMAGES];
        for (size_t ii = 0; ii < job->image_count && ii < AI_VISION_MAX_IMAGES; ii++) {
            img_ptrs[ii] = job->image_paths[ii];
        }
        char img_err[256] = {0};
        if (coding_image_analyze_files(img_ptrs,
                                       job->image_count,
                                       job->prompt,
                                       job->provider[0] ? job->provider : NULL,
                                       job->model[0] ? job->model : NULL,
                                       &image_ctx,
                                       img_err,
                                       sizeof(img_err)) != 0) {
            csilk_json_t* wp = csilk_json_object();
            csilk_json_add_string(wp, "session_id", job->session_id);
            csilk_json_add_string(wp, "message", img_err[0] ? img_err : "image analysis failed");
            send_notification(srv, "turn/error", wp);
            free(image_ctx);
            image_ctx = NULL;
        }
    }

    char* eff_user_prompt = NULL;
    const char* user_content = job->prompt;
    if ((prompt_hook_ctx && prompt_hook_ctx[0]) || (image_ctx && image_ctx[0])) {
        size_t need = strlen(user_content) +
                      (prompt_hook_ctx ? strlen(prompt_hook_ctx) : 0) +
                      (image_ctx ? strlen(image_ctx) : 0) + 96;
        eff_user_prompt = (char*)malloc(need);
        if (eff_user_prompt) {
            size_t pos = (size_t)snprintf(eff_user_prompt, need, "%s", user_content);
            if (image_ctx && image_ctx[0] && pos < need) {
                pos += (size_t)snprintf(eff_user_prompt + pos,
                                        need - pos,
                                        "\n\n[ATTACHED IMAGES ANALYSIS]\n%s",
                                        image_ctx);
            }
            if (prompt_hook_ctx && prompt_hook_ctx[0] && pos < need) {
                snprintf(eff_user_prompt + pos,
                         need - pos,
                         "\n\n[PROMPT HOOK CONTEXT]\n%s",
                         prompt_hook_ctx);
            }
            user_content = eff_user_prompt;
        }
    }
    free(image_ctx);
    free(prompt_hook_ctx);

    pthread_mutex_lock(&srv->state_lock);
    pico_undo_begin_turn_git(
        &srv->undo_stack, csilk_json_array_size(srv->history), user_content, srv->workspace_root);
    csilk_json_t* umsg = csilk_json_object();
    csilk_json_add_string(umsg, "role", "user");
    csilk_json_add_string(umsg, "content", user_content);
    csilk_json_array_append(srv->history, umsg);
    csilk_json_t* hist_copy = csilk_json_copy(srv->history);
    pthread_mutex_unlock(&srv->state_lock);
    free(eff_user_prompt);

    csilk_json_free(rctx.messages);
    rctx.messages = hist_copy;

    ai_runtime_callbacks_t cbs = {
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
    };

    ai_runtime_status_t status = ai_runtime_execute_stream(NULL, &rctx, &cbs, job);

    coding_hooks_run_stop(job->workspace_root,
                          job->session_id,
                          job->srv->turn_cancel ? "cancelled" : (status.code == AI_RUNTIME_ERR_OK ? "ok" : "error"),
                          rctx.stats.total_tokens,
                          job->accumulated ? job->accumulated : "");

    pthread_mutex_lock(&srv->state_lock);
    if (job->had_patch_success) {
        pico_undo_mark_mutation(&srv->undo_stack);
    }
    pico_undo_commit_turn(&srv->undo_stack);
    if (job->accumulated && job->accumulated[0]) {
        csilk_json_t* amsg = csilk_json_object();
        csilk_json_add_string(amsg, "role", "assistant");
        csilk_json_add_string(amsg, "content", job->accumulated);
        csilk_json_array_append(srv->history, amsg);
    } else if (status.code != AI_RUNTIME_ERR_OK && srv->history && csilk_json_is_array(srv->history)) {
        size_t hn = csilk_json_array_size(srv->history);
        if (hn > 0) {
            csilk_json_t* last = csilk_json_array_get(srv->history, hn - 1);
            const char*   role = last ? csilk_json_get_string(last, "role") : NULL;
            if (role && strcmp(role, "user") == 0) {
                csilk_json_t* next = csilk_json_array();
                for (size_t i = 0; i + 1 < hn; i++) {
                    csilk_json_t* item = csilk_json_array_get(srv->history, i);
                    if (item) {
                        csilk_json_array_append(next, csilk_json_copy(item));
                    }
                }
                csilk_json_free(srv->history);
                srv->history = next;
            }
        }
    }
    if (srv->history && csilk_json_array_size(srv->history) > 0) {
        pico_cli_session_meta_t smeta;
        memset(&smeta, 0, sizeof(smeta));
        snprintf(smeta.id, sizeof(smeta.id), "%s", srv->session_id);
        snprintf(smeta.title, sizeof(smeta.title), "%s", srv->session_title);
        snprintf(smeta.workspace_root, sizeof(smeta.workspace_root), "%s", srv->workspace_root);
        snprintf(smeta.provider, sizeof(smeta.provider), "%s", job->provider[0] ? job->provider : srv->coding_cfg.provider);
        snprintf(smeta.model, sizeof(smeta.model), "%s", job->model[0] ? job->model : srv->coding_cfg.model);
        snprintf(smeta.reasoning_effort, sizeof(smeta.reasoning_effort), "%s", job->reasoning_effort[0] ? job->reasoning_effort : srv->coding_cfg.reasoning_effort);
        smeta.sandbox = srv->sandbox;
        smeta.approval = srv->approval;
        smeta.updated_at = (int64_t)time(NULL);
        smeta.total_tokens = rctx.stats.total_tokens;
        smeta.compact_count = srv->compact_count;
        smeta.last_prompt_tokens = srv->last_prompt_tokens;
        smeta.total_cost = rctx.stats.total_cost;
        pico_cli_session_save(&smeta, srv->history);
    }
    srv->turn_running = false;
    pthread_mutex_unlock(&srv->state_lock);

    ai_runtime_context_free(&rctx);
    free(job->prompt);
    free(job->accumulated);
    free(job);
    return NULL;
}

/* -------------------------------------------------------------------------- */
/* RPC handlers                                                               */
/* -------------------------------------------------------------------------- */

static csilk_json_t*
build_providers_json(ai_config_t* cfg)
{
    csilk_json_t* arr = csilk_json_array();
    if (!cfg || !cfg->providers) {
        return arr;
    }
    for (int i = 0; i < cfg->provider_count; i++) {
        const ai_provider_t* p = &cfg->providers[i];
        csilk_json_t*        obj = csilk_json_object();
        csilk_json_add_string(obj, "provider_id", p->id);
        csilk_json_add_string(obj, "provider_name", p->name[0] ? p->name : p->id);
        csilk_json_t* models = csilk_json_array();
        for (int j = 0; j < p->model_count; j++) {
            if (p->models[j] && p->models[j][0]) {
                csilk_json_array_append(models, csilk_json_string_new(p->models[j]));
            }
        }
        csilk_json_add_array(obj, "models", models);
        csilk_json_array_append(arr, obj);
    }
    return arr;
}

static csilk_json_t*
build_features_json_locked(const app_server_t* srv)
{
    csilk_json_t* f = csilk_json_object();
    csilk_json_add_bool(f, "web_search", srv->enable_web_search);
    csilk_json_add_bool(f, "hooks", coding_hooks_is_enabled());
    csilk_json_add_bool(f, "mcp_pool", coding_local_mcp_is_pool_enabled());
    csilk_json_add_bool(f, "auto_compact", srv->coding_cfg.auto_compact_pct >= 0);
    csilk_json_add_bool(f, "bell", srv->coding_cfg.has_bell ? srv->coding_cfg.bell : false);
    csilk_json_add_bool(f,
                        "thinking",
                        srv->coding_cfg.has_thinking ? srv->coding_cfg.enable_thinking : false);
    csilk_json_add_bool(f,
                        "subagents",
                        srv->coding_cfg.has_subagents_enabled ? srv->coding_cfg.subagents_enabled
                                                              : true);
    return f;
}

static void
handle_initialize(app_server_t* srv, const csilk_json_t* id_node)
{
    ai_config_t*  cfg = ai_config_acquire();
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "server", "pico-agent-app-server");
    csilk_json_add_string(res, "version", "1.0.0");

    pthread_mutex_lock(&srv->state_lock);
    char* branch = NULL;
    char* status = NULL;
    char  ws_copy[PATH_MAX];
    char  sid_copy[64];
    char  trust_lvl[16] = {0};
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    snprintf(sid_copy, sizeof(sid_copy), "%s", srv->session_id);
    pico_coding_config_get_trust(srv->workspace_root, trust_lvl, sizeof(trust_lvl));
    coding_get_git_diff(srv->workspace_root, &branch, &status, NULL);
    csilk_json_add_string(res, "session_id", srv->session_id);
    csilk_json_add_string(res, "threadId", srv->session_id);
    csilk_json_add_string(res, "workspace_root", srv->workspace_root);
    csilk_json_add_string(res, "sandbox_mode", ai_sandbox_mode_to_string(srv->sandbox));
    csilk_json_add_string(res, "approval_policy", ai_approval_policy_to_string(srv->approval));
    csilk_json_add_string(res, "reasoning_effort", srv->coding_cfg.reasoning_effort[0] ? srv->coding_cfg.reasoning_effort : "auto");
    csilk_json_add_string(res, "personality", srv->coding_cfg.personality[0] ? srv->coding_cfg.personality : "pragmatic");
    csilk_json_add_bool(res, "web_search", srv->enable_web_search);
    csilk_json_add_int(res, "hooks_count", (int64_t)coding_hooks_total_count());
    {
        int    eff_cw = coding_compact_resolve_context_window_for_model(
            srv->coding_cfg.context_window, srv->coding_cfg.model);
        int    ac_pct = srv->coding_cfg.auto_compact_pct == 0 ? 80 : (srv->coding_cfg.auto_compact_pct < 0 ? 0 : srv->coding_cfg.auto_compact_pct);
        size_t est_tok = coding_compact_estimate_history_tokens(srv->history);
        size_t eff_tok = coding_compact_effective_context_tokens(est_tok, srv->last_prompt_tokens);
        int    ctx_pct = (int)((eff_tok * 100) / (size_t)eff_cw);
        if (ctx_pct > 100) {
            ctx_pct = 100;
        }
        csilk_json_add_int(res, "context_window", eff_cw);
        csilk_json_add_int(res, "auto_compact_pct", ac_pct);
        csilk_json_add_number(res, "context_tokens", (double)eff_tok);
        csilk_json_add_int(res, "context_pct", ctx_pct);
    }
    csilk_json_add_object(res, "features", build_features_json_locked(srv));
    csilk_json_add_string(res, "trust_level", trust_lvl[0] ? trust_lvl : "unset");
    csilk_json_add_bool(res, "bwrap_available", coding_bwrap_available());
    csilk_json_add_bool(res, "landlock_available", coding_landlock_available());
    csilk_json_add_int(res, "landlock_abi", coding_landlock_abi_version());
    csilk_json_add_string(res, "sandbox_backend", app_effective_sandbox_backend(srv->sandbox));
    csilk_json_add_string(res, "git_branch", branch ? branch : "");
    csilk_json_add_string(res, "git_status", status ? status : "");
    free(branch);
    free(status);
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_add_string(res, "default_provider", cfg ? cfg->default_provider : "");
    csilk_json_add_string(res, "default_model", cfg ? cfg->default_model : "");
    csilk_json_add_array(res, "providers", build_providers_json(cfg));
    if (cfg) {
        ai_config_release(cfg);
    }
    char* hook_ctx = NULL;
    coding_hooks_run_session_start(ws_copy, sid_copy, "startup", &hook_ctx);
    if (hook_ctx && hook_ctx[0]) {
        csilk_json_add_string(res, "session_start_context", hook_ctx);
    }
    free(hook_ctx);
    send_result_with_id(srv, id_node, res);
}

static void
handle_workspace_set(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* path = params ? csilk_json_get_string(params, "path") : NULL;
    const char* sandbox_s = params ? csilk_json_get_string(params, "sandbox_mode") : NULL;
    const char* approval_s = params ? csilk_json_get_string(params, "approval_policy") : NULL;
    bool        reset_session = params ? (csilk_json_get_bool(params, "reset_session") != 0) : false;

    char next_real[PATH_MAX] = {0};
    if (path && path[0]) {
        if (!realpath(path, next_real)) {
            send_error_with_id(srv, id_node, -32602, "workspace path does not exist");
            return;
        }
    }

    pthread_mutex_lock(&srv->state_lock);
    if (next_real[0]) {
        snprintf(srv->workspace_root, sizeof(srv->workspace_root), "%s", next_real);
    }
    if (sandbox_s && sandbox_s[0]) {
        srv->sandbox = ai_sandbox_mode_from_string(sandbox_s);
    }
    if (approval_s && approval_s[0]) {
        srv->approval = ai_approval_policy_from_string(approval_s);
    }
    const csilk_json_t* add_dirs = params ? csilk_json_get_array(params, "add_dirs") : NULL;
    if (add_dirs && csilk_json_is_array(add_dirs)) {
        srv->extra_writable_dir_count = 0;
        size_t adn = csilk_json_array_size(add_dirs);
        for (size_t i = 0; i < adn && srv->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
            const char* ds = csilk_json_string_value(csilk_json_array_get(add_dirs, i));
            if (ds && ds[0]) {
                snprintf(srv->extra_writable_dirs[srv->extra_writable_dir_count++],
                         PATH_MAX,
                         "%s",
                         ds);
            }
        }
    }
    if (reset_session) {
        csilk_json_free(srv->history);
        srv->history = csilk_json_array();
        pico_cli_session_generate_id(srv->session_id, sizeof(srv->session_id));
        srv->session_title[0] = '\0';
        ai_approval_session_cache_clear(&srv->approval_cache);
    }
    char ws_copy[PATH_MAX];
    char sid_copy[64];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    snprintf(sid_copy, sizeof(sid_copy), "%s", srv->session_id);
    ai_sandbox_mode_t    sb = srv->sandbox;
    ai_approval_policy_t ap = srv->approval;
    pthread_mutex_unlock(&srv->state_lock);

    char* hook_ctx = NULL;
    if (next_real[0] || reset_session) {
        coding_hooks_run_session_start(ws_copy, sid_copy, reset_session ? "reset" : "workspace_set", &hook_ctx);
    }

    char* branch = NULL;
    char* status = NULL;
    coding_get_git_diff(ws_copy, &branch, &status, NULL);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "workspace_root", ws_copy);
    csilk_json_add_string(res, "sandbox_mode", ai_sandbox_mode_to_string(sb));
    csilk_json_add_string(res, "approval_policy", ai_approval_policy_to_string(ap));
    csilk_json_add_string(res, "git_branch", branch ? branch : "");
    csilk_json_add_string(res, "git_status", status ? status : "");
    if (hook_ctx && hook_ctx[0]) {
        csilk_json_add_string(res, "session_start_context", hook_ctx);
    }
    free(hook_ctx);
    free(branch);
    free(status);
    send_result_with_id(srv, id_node, res);
}

static void
handle_git_diff(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    char* branch = NULL;
    char* status = NULL;
    char* diff = NULL;
    coding_get_git_diff(ws_copy, &branch, &status, &diff);

    bool diff_truncated = false;
    if (diff) {
        size_t dlen = strlen(diff);
        const size_t max_diff_bytes = 24576;
        if (dlen > max_diff_bytes) {
            size_t cut = max_diff_bytes;
            while (cut > 0 && ((unsigned char)diff[cut] & 0xC0) == 0x80) {
                cut--;
            }
            const char* note = "\n... [diff truncated]\n";
            size_t nlen = strlen(note);
            char* trimmed = (char*)malloc(cut + nlen + 1);
            if (trimmed) {
                memcpy(trimmed, diff, cut);
                memcpy(trimmed + cut, note, nlen + 1);
                free(diff);
                diff = trimmed;
                diff_truncated = true;
            } else {
                diff[cut] = '\0';
                diff_truncated = true;
            }
        }
        /* Replace any invalid UTF-8 byte sequences (e.g. mid-char truncation from shell_run) so yyjson never fails */
        unsigned char* u = (unsigned char*)diff;
        size_t         ulen = strlen(diff);
        for (size_t i = 0; i < ulen; ) {
            unsigned char b0 = u[i];
            if (b0 < 0x80) {
                i++;
            } else if ((b0 & 0xE0) == 0xC0 && i + 1 < ulen && (u[i + 1] & 0xC0) == 0x80 && b0 >= 0xC2) {
                i += 2;
            } else if ((b0 & 0xF0) == 0xE0 && i + 2 < ulen && (u[i + 1] & 0xC0) == 0x80 && (u[i + 2] & 0xC0) == 0x80) {
                i += 3;
            } else if ((b0 & 0xF8) == 0xF0 && i + 3 < ulen && (u[i + 1] & 0xC0) == 0x80 && (u[i + 2] & 0xC0) == 0x80 && (u[i + 3] & 0xC0) == 0x80 && b0 <= 0xF4) {
                i += 4;
            } else {
                u[i++] = '?';
            }
        }
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "branch", branch ? branch : "");
    csilk_json_add_string(res, "status", status ? status : "");
    csilk_json_add_string(res, "diff", diff ? diff : "");
    csilk_json_add_bool(res, "truncated", diff_truncated);
    free(branch);
    free(status);
    free(diff);
    send_result_with_id(srv, id_node, res);
}

static void
handle_turn_start(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* prompt = params ? csilk_json_get_string(params, "prompt") : NULL;
    char*       input_prompt_owned = NULL;
    char        extra_imgs[AI_VISION_MAX_IMAGES][PATH_MAX];
    size_t      extra_img_cnt = 0;

    if ((!prompt || !prompt[0]) && params) {
        const csilk_json_t* inp = csilk_json_get(params, "input");
        if (inp && csilk_json_is_string(inp)) {
            prompt = csilk_json_string_value(inp);
        } else if (inp && csilk_json_is_array(inp)) {
            size_t cap = 256;
            size_t len = 0;
            input_prompt_owned = (char*)malloc(cap);
            if (input_prompt_owned) {
                input_prompt_owned[0] = '\0';
                size_t n = csilk_json_array_size(inp);
                for (size_t i = 0; i < n; i++) {
                    const csilk_json_t* it = csilk_json_array_get(inp, i);
                    if (!it || !csilk_json_is_object(it)) {
                        continue;
                    }
                    const char* ty = csilk_json_get_string(it, "type");
                    if (ty && strcmp(ty, "text") == 0) {
                        const char* tx = csilk_json_get_string(it, "text");
                        if (tx && tx[0]) {
                            size_t tl = strlen(tx);
                            if (len + tl + 2 > cap) {
                                size_t ncap = (cap * 2) + tl + 2;
                                char*  nb = (char*)realloc(input_prompt_owned, ncap);
                                if (nb) {
                                    input_prompt_owned = nb;
                                    cap = ncap;
                                }
                            }
                            if (len + tl + 2 <= cap) {
                                if (len > 0) {
                                    input_prompt_owned[len++] = '\n';
                                }
                                memcpy(input_prompt_owned + len, tx, tl);
                                len += tl;
                                input_prompt_owned[len] = '\0';
                            }
                        }
                    } else if (ty && strcmp(ty, "localImage") == 0 &&
                               extra_img_cnt < AI_VISION_MAX_IMAGES) {
                        const char* ip = csilk_json_get_string(it, "path");
                        if (ip && ip[0]) {
                            snprintf(extra_imgs[extra_img_cnt++], PATH_MAX, "%s", ip);
                        }
                    }
                }
                if (input_prompt_owned[0]) {
                    prompt = input_prompt_owned;
                }
            }
        }
    }

    if (!prompt || !prompt[0]) {
        free(input_prompt_owned);
        send_error_with_id(srv, id_node, -32602, "prompt is required");
        return;
    }

    pthread_mutex_lock(&srv->state_lock);
    if (srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        free(input_prompt_owned);
        send_error_with_id(srv, id_node, -32001, "a turn is already running");
        return;
    }

    turn_job_t* job = (turn_job_t*)calloc(1, sizeof(*job));
    if (!job) {
        pthread_mutex_unlock(&srv->state_lock);
        free(input_prompt_owned);
        send_error_with_id(srv, id_node, -32000, "out of memory");
        return;
    }
    job->srv = srv;
    const char* sid = csilk_json_get_string(params, "session_id");
    if (!sid || !sid[0]) {
        sid = csilk_json_get_string(params, "threadId");
    }
    snprintf(job->session_id, sizeof(job->session_id), "%s", (sid && sid[0]) ? sid : srv->session_id);
    job->prompt = strdup(prompt);
    free(input_prompt_owned);
    if (!job->prompt) {
        pthread_mutex_unlock(&srv->state_lock);
        free(job);
        send_error_with_id(srv, id_node, -32000, "out of memory");
        return;
    }

    const csilk_json_t* imgs = params ? csilk_json_get_array(params, "images") : NULL;
    if (imgs && csilk_json_is_array(imgs)) {
        size_t in = csilk_json_array_size(imgs);
        for (size_t i = 0; i < in && job->image_count < AI_VISION_MAX_IMAGES; i++) {
            const char* raw_p = csilk_json_string_value(csilk_json_array_get(imgs, i));
            if (raw_p && raw_p[0]) {
                char resolved[PATH_MAX];
                char ierr[256] = {0};
                if (coding_resolve_path(srv->workspace_root, raw_p, false, true, false,
                                        resolved, sizeof(resolved), ierr, sizeof(ierr)) == 0 &&
                    access(resolved, R_OK) == 0) {
                    snprintf(job->image_paths[job->image_count++], PATH_MAX, "%s", resolved);
                }
            }
        }
    }
    for (size_t i = 0; i < extra_img_cnt && job->image_count < AI_VISION_MAX_IMAGES; i++) {
        char resolved[PATH_MAX];
        char ierr[256] = {0};
        if (coding_resolve_path(srv->workspace_root, extra_imgs[i], false, true, false,
                                resolved, sizeof(resolved), ierr, sizeof(ierr)) == 0 &&
            access(resolved, R_OK) == 0) {
            snprintf(job->image_paths[job->image_count++], PATH_MAX, "%s", resolved);
        }
    }
    const char* prov = csilk_json_get_string(params, "provider");
    const char* model = csilk_json_get_string(params, "model");
    const char* effort = csilk_json_get_string(params, "reasoning_effort");
    if (prov && prov[0]) {
        snprintf(job->provider, sizeof(job->provider), "%s", prov);
    }
    if (model && model[0]) {
        snprintf(job->model, sizeof(job->model), "%s", model);
    }
    if (effort && effort[0]) {
        snprintf(job->reasoning_effort, sizeof(job->reasoning_effort), "%s", effort);
    } else if (srv->coding_cfg.reasoning_effort[0]) {
        snprintf(job->reasoning_effort, sizeof(job->reasoning_effort), "%s", srv->coding_cfg.reasoning_effort);
    }
    job->enable_thinking = (csilk_json_get_bool(params, "enable_thinking") != 0);
    job->enable_web_search = srv->enable_web_search;
    snprintf(job->workspace_root, sizeof(job->workspace_root), "%s", srv->workspace_root);
    for (size_t ei = 0;
         ei < srv->extra_writable_dir_count && ei < AI_MAX_EXTRA_WRITABLE_DIRS;
         ei++) {
        snprintf(job->extra_writable_dirs[ei],
                 sizeof(job->extra_writable_dirs[ei]),
                 "%s",
                 srv->extra_writable_dirs[ei]);
    }
    job->extra_writable_dir_count = srv->extra_writable_dir_count;
    job->sandbox = srv->sandbox;
    const char* sb_ovr = csilk_json_get_string(params, "sandbox_mode");
    if (sb_ovr && sb_ovr[0]) {
        ai_sandbox_mode_t req_sb = ai_sandbox_mode_from_string(sb_ovr);
        /* Only allow tightening sandbox per-turn (e.g. read-only for review/start) */
        if (req_sb < srv->sandbox) {
            job->sandbox = req_sb;
        }
    }
    job->approval = srv->approval;

    srv->turn_cancel = false;
    srv->turn_running = true;
    if (pthread_create(&srv->turn_thread, NULL, turn_worker_thread, job) != 0) {
        srv->turn_running = false;
        pthread_mutex_unlock(&srv->state_lock);
        free(job->prompt);
        free(job);
        send_error_with_id(srv, id_node, -32000, "failed to start worker thread");
        return;
    }
    pthread_detach(srv->turn_thread);
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "accepted", true);
    send_result_with_id(srv, id_node, res);
}

static void
handle_turn_cancel(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    srv->turn_cancel = true;
    pthread_cond_broadcast(&srv->approval_cond);
    pthread_mutex_unlock(&srv->state_lock);
    (void)coding_subagent_cancel("all", NULL, 0);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "cancelled", true);
    send_result_with_id(srv, id_node, res);
}

static void
handle_approval_respond(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* req_id = params ? csilk_json_get_string(params, "request_id") : NULL;
    const char* dec_s = params ? csilk_json_get_string(params, "decision") : NULL;
    const char* feedback = params ? csilk_json_get_string(params, "feedback") : NULL;
    if (!req_id || !req_id[0]) {
        send_error_with_id(srv, id_node, -32602, "request_id is required");
        return;
    }

    bool matched = false;
    pthread_mutex_lock(&srv->state_lock);
    for (int i = 0; i < APP_MAX_PENDING_APPROVALS; i++) {
        if (srv->approvals[i].active && strcmp(srv->approvals[i].request_id, req_id) == 0) {
            srv->approvals[i].decision = ai_approval_decision_from_string(dec_s);
            if (feedback && feedback[0]) {
                snprintf(srv->approvals[i].feedback,
                         sizeof(srv->approvals[i].feedback),
                         "%s",
                         feedback);
            }
            srv->approvals[i].resolved = true;
            matched = true;
            pthread_cond_broadcast(&srv->approval_cond);
            break;
        }
    }
    pthread_mutex_unlock(&srv->state_lock);

    if (!matched) {
        send_error_with_id(srv, id_node, -32004, "approval request not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    send_result_with_id(srv, id_node, res);
}

static void
handle_session_reset(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_free(srv->history);
    srv->history = csilk_json_array();
    pico_cli_session_generate_id(srv->session_id, sizeof(srv->session_id));
    srv->session_title[0] = '\0';
    srv->last_prompt_tokens = 0;
    srv->compact_count = 0;
    srv->active_plan_json[0] = '\0';
    ai_approval_session_cache_clear(&srv->approval_cache);
    char sid_copy[64];
    snprintf(sid_copy, sizeof(sid_copy), "%s", srv->session_id);
    pthread_mutex_unlock(&srv->state_lock);
    coding_subagent_shutdown_all();

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "session_id", sid_copy);
    csilk_json_add_string(res, "threadId", sid_copy);
    send_result_with_id(srv, id_node, res);
}

static void
handle_session_list(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    pico_cli_session_meta_t items[24];
    int                     cnt = pico_cli_session_list(ws_copy, items, 24);
    csilk_json_t*           arr = csilk_json_array();
    for (int i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "id", items[i].id);
        csilk_json_add_string(o, "title", items[i].title);
        if (items[i].git_branch[0]) {
            csilk_json_add_string(o, "git_branch", items[i].git_branch);
        }
        if (items[i].git_commit[0]) {
            csilk_json_add_string(o, "git_commit", items[i].git_commit);
        }
        if (items[i].forked_from[0]) {
            csilk_json_add_string(o, "forked_from", items[i].forked_from);
        }
        csilk_json_add_number(o, "message_count", (double)items[i].message_count);
        csilk_json_add_number(o, "created_at", (double)items[i].created_at);
        csilk_json_add_number(o, "updated_at", (double)items[i].updated_at);
        csilk_json_add_number(o, "total_tokens", (double)items[i].total_tokens);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "sessions", arr);
    send_result_with_id(srv, id_node, res);
}

static void
handle_session_resume(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* sid = params ? csilk_json_get_string(params, "session_id") : NULL;
    if ((!sid || !sid[0]) && params) {
        sid = csilk_json_get_string(params, "threadId");
    }
    if (!sid || !sid[0]) {
        send_error_with_id(srv, id_node, -32602, "session_id is required");
        return;
    }
    pico_cli_session_meta_t meta;
    csilk_json_t*           hist = NULL;
    if (pico_cli_session_load(sid, &meta, &hist) != 0 || !hist) {
        csilk_json_free(hist);
        send_error_with_id(srv, id_node, -32004, "session not found");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_free(srv->history);
    srv->history = hist;
    srv->last_prompt_tokens = meta.last_prompt_tokens;
    srv->compact_count = meta.compact_count;
    srv->active_plan_json[0] = '\0';
    snprintf(srv->session_id, sizeof(srv->session_id), "%s", meta.id);
    snprintf(srv->session_title, sizeof(srv->session_title), "%s", meta.title);
    size_t mc = csilk_json_array_size(srv->history);
    int    eff_cw = coding_compact_resolve_context_window_for_model(
        srv->coding_cfg.context_window,
        meta.model[0] ? meta.model : srv->coding_cfg.model);
    size_t est_tok = coding_compact_estimate_history_tokens(srv->history);
    size_t eff_tok = coding_compact_effective_context_tokens(est_tok, srv->last_prompt_tokens);
    int    ctx_pct = (int)((eff_tok * 100) / (size_t)eff_cw);
    if (ctx_pct > 100) {
        ctx_pct = 100;
    }
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "id", meta.id);
    csilk_json_add_number(res, "message_count", (double)mc);
    csilk_json_add_number(res, "context_tokens", (double)eff_tok);
    csilk_json_add_int(res, "context_window", eff_cw);
    csilk_json_add_int(res, "context_pct", ctx_pct);
    csilk_json_add_int(res, "compact_count", meta.compact_count);
    send_result_with_id(srv, id_node, res);
}

static void
handle_session_fork(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* sid = params ? csilk_json_get_string(params, "session_id") : NULL;
    if ((!sid || !sid[0]) && params) {
        sid = csilk_json_get_string(params, "threadId");
    }
    if (!sid || !sid[0]) {
        send_error_with_id(srv, id_node, -32602, "session_id is required");
        return;
    }
    pico_cli_session_meta_t meta;
    csilk_json_t*           hist = NULL;
    if (pico_cli_session_fork(sid, &meta, &hist) != 0 || !hist) {
        csilk_json_free(hist);
        send_error_with_id(srv, id_node, -32004, "failed to fork session");
        return;
    }
    size_t mc = csilk_json_array_size(hist);
    csilk_json_free(hist);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "id", meta.id);
    csilk_json_add_number(res, "message_count", (double)mc);
    send_result_with_id(srv, id_node, res);
}

static void
handle_skills_list(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    coding_skill_meta_t items[64];
    size_t              cnt = coding_skills_discover(ws_copy, items, 64);
    csilk_json_t*       arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", items[i].name);
        csilk_json_add_string(o, "description", items[i].description);
        csilk_json_add_string(o, "source", items[i].source);
        csilk_json_add_string(o, "path", items[i].path);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "skills", arr);
    send_result_with_id(srv, id_node, res);
}

static void
handle_mcp_list(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    coding_local_mcp_server_info_t items[32];
    size_t                         cnt = coding_local_mcp_list_servers(ws_copy, items, 32);
    csilk_json_t*                  arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", items[i].name);
        csilk_json_add_string(o, "transport", items[i].transport);
        csilk_json_add_string(o, "target", items[i].target);
        csilk_json_add_bool(o, "enabled", items[i].enabled);
        csilk_json_add_number(o, "timeout_ms", (double)items[i].timeout_ms);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "servers", arr);
    send_result_with_id(srv, id_node, res);
}

static void
handle_config_read(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char                 ws_copy[PATH_MAX];
    char                 prof_copy[64];
    ai_sandbox_mode_t    sb = srv->sandbox;
    ai_approval_policy_t ap = srv->approval;
    size_t               dir_cnt = srv->extra_writable_dir_count;
    char                 dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    for (size_t i = 0; i < dir_cnt; i++) {
        snprintf(dirs[i], PATH_MAX, "%s", srv->extra_writable_dirs[i]);
    }
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    snprintf(prof_copy, sizeof(prof_copy), "%s", srv->profile);
    pico_coding_config_t cfg_copy = srv->coding_cfg;
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* add_arr = csilk_json_array();
    for (size_t i = 0; i < dir_cnt; i++) {
        csilk_json_array_append(add_arr, csilk_json_string_new(dirs[i]));
    }
    char          inst_paths[34][PATH_MAX];
    size_t        inst_cnt = coding_discover_instruction_files(ws_copy, inst_paths, 34);
    csilk_json_t* inst_arr = csilk_json_array();
    for (size_t i = 0; i < inst_cnt; i++) {
        csilk_json_array_append(inst_arr, csilk_json_string_new(inst_paths[i]));
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "profile", prof_copy[0] ? prof_copy : cfg_copy.profile);
    csilk_json_add_string(res, "provider", cfg_copy.provider);
    csilk_json_add_string(res, "model", cfg_copy.model);
    csilk_json_add_string(res, "reasoning_effort", cfg_copy.reasoning_effort);
    csilk_json_add_string(res, "personality", cfg_copy.personality[0] ? cfg_copy.personality : "pragmatic");
    csilk_json_add_string(res, "sandbox_mode", ai_sandbox_mode_to_string(sb));
    csilk_json_add_string(res, "approval_policy", ai_approval_policy_to_string(ap));
    csilk_json_add_bool(res, "web_search", srv->enable_web_search);
    csilk_json_add_int(res, "hooks_count", (int64_t)coding_hooks_total_count());
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t* feat_obj = build_features_json_locked(srv);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_add_object(res, "features", feat_obj);
    csilk_json_add_int(res, "auto_compact_pct", cfg_copy.auto_compact_pct == 0 ? 80 : (cfg_copy.auto_compact_pct < 0 ? 0 : cfg_copy.auto_compact_pct));
    csilk_json_add_string(res, "env_policy", ai_env_policy_mode_to_string(cfg_copy.env_policy.mode));
    csilk_json_add_string(res, "trust_level", cfg_copy.workspace_trust_level[0] ? cfg_copy.workspace_trust_level : "unset");
    csilk_json_add_bool(res, "sandbox_network_access", cfg_copy.has_sandbox_network ? cfg_copy.sandbox_network_access : false);
    csilk_json_add_int(res, "project_doc_max_bytes", cfg_copy.project_doc_max_bytes > 0 ? cfg_copy.project_doc_max_bytes : 32768);
    csilk_json_add_string(res, "model_verbosity", cfg_copy.model_verbosity[0] ? cfg_copy.model_verbosity : "default");
    csilk_json_add_string(res, "history_persistence", cfg_copy.history_disabled ? "none" : "save-all");
    csilk_json_add_bool(res, "tui_mouse_scroll", cfg_copy.tui_mouse_scroll);
    csilk_json_add_string(res,
                          "subagent_auto_mode",
                          cfg_copy.has_subagent_auto_mode ? cfg_copy.subagent_auto_mode : "auto");
    csilk_json_add_array(res, "add_dirs", add_arr);
    csilk_json_add_array(res, "instruction_files", inst_arr);
    send_result_with_id(srv, id_node, res);
}

static void
handle_config_update(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    if (!params || !csilk_json_is_object(params)) {
        send_error_with_id(srv, id_node, -32602, "params object required");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    const char* s = csilk_json_get_string(params, "sandbox_mode");
    if (s && s[0]) {
        srv->sandbox = ai_sandbox_mode_from_string(s);
    }
    s = csilk_json_get_string(params, "approval_policy");
    if (s && s[0]) {
        srv->approval = ai_approval_policy_from_string(s);
    }
    s = csilk_json_get_string(params, "provider");
    if (s && s[0]) {
        snprintf(srv->coding_cfg.provider, sizeof(srv->coding_cfg.provider), "%s", s);
    }
    s = csilk_json_get_string(params, "model");
    if (s && s[0]) {
        snprintf(srv->coding_cfg.model, sizeof(srv->coding_cfg.model), "%s", s);
    }
    s = csilk_json_get_string(params, "reasoning_effort");
    if (s && s[0]) {
        snprintf(srv->coding_cfg.reasoning_effort, sizeof(srv->coding_cfg.reasoning_effort), "%s", s);
    }
    s = csilk_json_get_string(params, "personality");
    if (s && s[0]) {
        if (strcasecmp(s, "friendly") == 0) {
            snprintf(srv->coding_cfg.personality, sizeof(srv->coding_cfg.personality), "friendly");
        } else if (strcasecmp(s, "terse") == 0) {
            snprintf(srv->coding_cfg.personality, sizeof(srv->coding_cfg.personality), "terse");
        } else {
            snprintf(srv->coding_cfg.personality, sizeof(srv->coding_cfg.personality), "pragmatic");
        }
        coding_context_set_overrides(srv->coding_cfg.personality, NULL, NULL);
    }
    s = csilk_json_get_string(params, "developer_instructions");
    if (s) {
        snprintf(srv->coding_cfg.developer_instructions,
                 sizeof(srv->coding_cfg.developer_instructions),
                 "%s",
                 s);
        coding_context_set_overrides(NULL, srv->coding_cfg.developer_instructions, NULL);
    }
    const csilk_json_t* hk_n = csilk_json_get(params, "hooks_enabled");
    if (hk_n && csilk_json_is_bool(hk_n)) {
        coding_hooks_set_enabled(csilk_json_bool_value(hk_n));
    }
    const csilk_json_t* mp_n = csilk_json_get(params, "mcp_pool");
    if (mp_n && csilk_json_is_bool(mp_n)) {
        coding_local_mcp_set_pool_enabled(csilk_json_bool_value(mp_n));
    }
    const csilk_json_t* ws_n = csilk_json_get(params, "web_search");
    if (ws_n && csilk_json_is_bool(ws_n)) {
        srv->enable_web_search = csilk_json_bool_value(ws_n);
    }
    const csilk_json_t* sna_n = csilk_json_get(params, "sandbox_network_access");
    if (sna_n && csilk_json_is_bool(sna_n)) {
        bool bv = csilk_json_bool_value(sna_n);
        srv->coding_cfg.has_sandbox_network = true;
        srv->coding_cfg.sandbox_network_access = bv;
        coding_sandbox_set_default_network_access(bv);
    }
    s = csilk_json_get_string(params, "model_verbosity");
    if (s && s[0]) {
        if (strcasecmp(s, "low") == 0) {
            snprintf(srv->coding_cfg.model_verbosity, sizeof(srv->coding_cfg.model_verbosity), "low");
        } else if (strcasecmp(s, "medium") == 0) {
            snprintf(srv->coding_cfg.model_verbosity, sizeof(srv->coding_cfg.model_verbosity), "medium");
        } else if (strcasecmp(s, "high") == 0) {
            snprintf(srv->coding_cfg.model_verbosity, sizeof(srv->coding_cfg.model_verbosity), "high");
        } else if (strcasecmp(s, "default") == 0 || strcasecmp(s, "auto") == 0) {
            srv->coding_cfg.model_verbosity[0] = '\0';
        }
        coding_context_set_verbosity(srv->coding_cfg.model_verbosity);
    }
    s = csilk_json_get_string(params, "subagent_auto_mode");
    if (s && s[0] && coding_subagent_auto_mode_is_valid(s)) {
        coding_subagent_auto_mode_t am = coding_subagent_auto_mode_from_string(s);
        const char*                 norm = coding_subagent_auto_mode_to_string(am);
        srv->coding_cfg.has_subagent_auto_mode = true;
        snprintf(srv->coding_cfg.subagent_auto_mode,
                 sizeof(srv->coding_cfg.subagent_auto_mode),
                 "%s",
                 norm);
        coding_subagent_set_auto_mode(am);
    }
    const csilk_json_t* pdmb_n = csilk_json_get(params, "project_doc_max_bytes");
    if (pdmb_n && csilk_json_is_number(pdmb_n)) {
        int v = (int)csilk_json_as_int64(pdmb_n, 0);
        if (v >= 4096 && v <= 131072) {
            srv->coding_cfg.project_doc_max_bytes = v;
            coding_context_set_doc_config((size_t)v,
                                          srv->coding_cfg.project_doc_fallback_filenames,
                                          srv->coding_cfg.project_doc_fallback_count);
        }
    }
    const csilk_json_t* dirs_n = csilk_json_get_array(params, "add_dirs");
    if (dirs_n && csilk_json_is_array(dirs_n)) {
        srv->extra_writable_dir_count = 0;
        size_t n = csilk_json_array_size(dirs_n);
        for (size_t i = 0; i < n && srv->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
            const char* d = csilk_json_string_value(csilk_json_array_get(dirs_n, i));
            if (d && d[0]) {
                snprintf(srv->extra_writable_dirs[srv->extra_writable_dir_count++], PATH_MAX, "%s", d);
            }
        }
    }
    pthread_mutex_unlock(&srv->state_lock);
    handle_config_read(srv, id_node);
}

static void
handle_config_trust(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const csilk_json_t* tn = params ? csilk_json_get(params, "trusted") : NULL;
    if (!tn || !csilk_json_is_bool(tn)) {
        send_error_with_id(srv, id_node, -32602, "params.trusted (boolean) is required");
        return;
    }
    bool trusted = csilk_json_bool_value(tn);
    char ws[PATH_MAX];
    char prof[64];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    snprintf(prof, sizeof(prof), "%s", srv->profile);
    pthread_mutex_unlock(&srv->state_lock);

    char err_buf[256] = {0};
    if (pico_coding_config_set_trust(ws, trusted, err_buf, sizeof(err_buf)) != 0) {
        send_error_with_id(srv, id_node, -32000, err_buf[0] ? err_buf : "failed to update trust");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    pico_coding_config_load(ws, prof[0] ? prof : NULL, &srv->coding_cfg);
    coding_exec_policy_set_rules(srv->coding_cfg.exec_rules, srv->coding_cfg.exec_rule_count);
    coding_shell_env_policy_set(&srv->coding_cfg.env_policy);
    coding_hooks_set(&srv->coding_cfg.hooks);
    coding_sandbox_set_default_network_access(srv->coding_cfg.has_sandbox_network
                                                  ? srv->coding_cfg.sandbox_network_access
                                                  : false);
    coding_context_set_overrides(srv->coding_cfg.personality,
                                 srv->coding_cfg.developer_instructions,
                                 srv->coding_cfg.model_instructions_file);
    coding_context_set_doc_config((size_t)(srv->coding_cfg.project_doc_max_bytes > 0
                                               ? srv->coding_cfg.project_doc_max_bytes
                                               : 0),
                                  srv->coding_cfg.project_doc_fallback_filenames,
                                  srv->coding_cfg.project_doc_fallback_count);
    coding_context_set_verbosity(srv->coding_cfg.model_verbosity);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "trust_level", srv->coding_cfg.workspace_trust_level[0] ? srv->coding_cfg.workspace_trust_level : "unset");
    csilk_json_add_bool(res, "restricted", srv->coding_cfg.workspace_trust_restricted);
    pthread_mutex_unlock(&srv->state_lock);
    send_result_with_id(srv, id_node, res);
}

static void
handle_doctor_run(app_server_t* srv, const csilk_json_t* id_node)
{
    char              ws[PATH_MAX];
    char              prof[64];
    char              prov[64];
    ai_sandbox_mode_t sb;
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    snprintf(prof, sizeof(prof), "%s", srv->profile);
    snprintf(prov, sizeof(prov), "%s", srv->coding_cfg.provider);
    sb = srv->sandbox;
    pthread_mutex_unlock(&srv->state_lock);

    pico_coding_config_t cfg;
    pico_coding_config_load(ws, prof[0] ? prof : NULL, &cfg);
    char peff[64] = {0}, meff[128] = {0}, pwarn[256] = {0};
    bool prov_ready = pico_cli_check_provider_ready(
        prov[0] ? prov : NULL, peff, sizeof(peff), meff, sizeof(meff), pwarn, sizeof(pwarn));
    char inst_paths[34][PATH_MAX];
    size_t inst_cnt = coding_discover_instruction_files(ws, inst_paths, 34);
    coding_skill_meta_t skills[64];
    size_t skill_cnt = coding_skills_discover(ws, skills, 64);
    coding_prompt_meta_t prompts[64];
    size_t prompt_cnt = coding_prompts_discover(ws, prompts, 64);
    coding_local_mcp_server_info_t mcps[32];
    size_t mcp_cnt = coding_local_mcp_list_servers(ws, mcps, 32);
    coding_subagent_def_t sa_defs[32];
    size_t sa_def_cnt = coding_subagent_discover_defs(ws, sa_defs, 32);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", prov_ready);
    csilk_json_add_string(res, "workspace_root", ws);
    csilk_json_add_bool(res, "bwrap_available", coding_bwrap_available());
    csilk_json_add_bool(res, "landlock_available", coding_landlock_available());
    csilk_json_add_int(res, "landlock_abi", coding_landlock_abi_version());
    csilk_json_add_string(res, "sandbox_backend", app_effective_sandbox_backend(sb));
    csilk_json_add_int(res,
                       "context_window",
                       coding_compact_resolve_context_window_for_model(
                           cfg.context_window, cfg.model[0] ? cfg.model : meff));
    csilk_json_add_string(res, "trust_level", cfg.workspace_trust_level[0] ? cfg.workspace_trust_level : "unset");
    csilk_json_add_bool(res, "restricted", cfg.workspace_trust_restricted);
    csilk_json_add_bool(res, "provider_ready", prov_ready);
    csilk_json_add_string(res, "provider", peff);
    csilk_json_add_string(res, "model", meff);
    csilk_json_add_string(res, "provider_warning", pwarn);
    csilk_json_add_int(res, "instruction_files", (int64_t)inst_cnt);
    csilk_json_add_int(res, "skills", (int64_t)skill_cnt);
    csilk_json_add_int(res, "prompts", (int64_t)prompt_cnt);
    csilk_json_add_int(res, "mcp_servers", (int64_t)mcp_cnt);
    csilk_json_add_int(res, "subagent_defs", (int64_t)sa_def_cnt);
    csilk_json_add_int(res, "exec_policy_rules", (int64_t)cfg.exec_rule_count);
    csilk_json_add_int(res, "hooks", (int64_t)coding_hooks_total_count());
    csilk_json_add_bool(res, "sandbox_network_access", cfg.has_sandbox_network ? cfg.sandbox_network_access : false);
    send_result_with_id(srv, id_node, res);
}

static void
handle_session_search(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* query = params ? csilk_json_get_string(params, "query") : NULL;
    bool        all = params ? csilk_json_as_bool(csilk_json_get(params, "all"), false) : false;
    char        ws[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    pico_cli_session_meta_t items[64];
    int n = pico_cli_session_list(all ? NULL : ws, items, 64);
    if (n < 0) n = 0;

    csilk_json_t* arr = csilk_json_array();
    for (int i = 0; i < n; i++) {
        const char* matched_in = NULL;
        if (!query || !query[0]) {
            matched_in = "all";
        } else if (strcasestr(items[i].title, query) != NULL) {
            matched_in = "title";
        } else if (strcasestr(items[i].id, query) != NULL) {
            matched_in = "id";
        } else if (strcasestr(items[i].workspace_root, query) != NULL) {
            matched_in = "workspace";
        } else {
            pico_cli_session_meta_t m2;
            csilk_json_t*           hist = NULL;
            if (pico_cli_session_load(items[i].id, &m2, &hist) == 0 && hist) {
                size_t mc = csilk_json_array_size(hist);
                for (size_t mi = 0; mi < mc; mi++) {
                    const csilk_json_t* msg = csilk_json_array_get(hist, mi);
                    const char* content = msg ? csilk_json_get_string(msg, "content") : NULL;
                    if (content && strcasestr(content, query) != NULL) {
                        matched_in = "message";
                        break;
                    }
                }
            }
            csilk_json_free(hist);
        }
        if (!matched_in) continue;
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "id", items[i].id);
        csilk_json_add_string(o, "title", items[i].title);
        csilk_json_add_string(o, "workspace_root", items[i].workspace_root);
        csilk_json_add_int(o, "message_count", items[i].message_count);
        csilk_json_add_int(o, "total_tokens", items[i].total_tokens);
        csilk_json_add_int(o, "updated_at", items[i].updated_at);
        csilk_json_add_string(o, "matched_in", matched_in);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "sessions", arr);
    send_result_with_id(srv, id_node, res);
}

static void
handle_session_export(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* req_sid = params ? csilk_json_get_string(params, "session_id") : NULL;
    char        sid[64] = {0};
    char        ws[PATH_MAX] = {0};
    char        model[128] = {0};
    csilk_json_t* hist = NULL;
    if (req_sid && req_sid[0]) {
        pico_cli_session_meta_t meta;
        if (pico_cli_session_load(req_sid, &meta, &hist) != 0 || !hist) {
            csilk_json_free(hist);
            send_error_with_id(srv, id_node, -32004, "session not found");
            return;
        }
        snprintf(sid, sizeof(sid), "%s", meta.id);
        snprintf(ws, sizeof(ws), "%s", meta.workspace_root);
        snprintf(model, sizeof(model), "%s", meta.model);
    } else {
        pthread_mutex_lock(&srv->state_lock);
        snprintf(sid, sizeof(sid), "%s", srv->session_id);
        snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
        snprintf(model, sizeof(model), "%s", srv->coding_cfg.model);
        hist = srv->history ? csilk_json_copy(srv->history) : csilk_json_array();
        pthread_mutex_unlock(&srv->state_lock);
    }

    char tmp_path[] = "/tmp/pico-export-XXXXXX";
    int  fd = mkstemp(tmp_path);
    if (fd < 0) {
        csilk_json_free(hist);
        send_error_with_id(srv, id_node, -32000, "failed to create temp file");
        return;
    }
    close(fd);
    int erc = pico_cli_export_markdown(tmp_path, ws, model, hist);
    csilk_json_free(hist);
    if (erc != 0) {
        unlink(tmp_path);
        send_error_with_id(srv, id_node, -32000, "failed to export session markdown");
        return;
    }
    char* md = NULL;
    FILE* fp = fopen(tmp_path, "rb");
    if (fp) {
        if (fseek(fp, 0, SEEK_END) == 0) {
            long sz = ftell(fp);
            if (sz >= 0 && sz <= 4 * 1024 * 1024) {
                rewind(fp);
                md = (char*)malloc((size_t)sz + 1);
                if (md) {
                    size_t got = fread(md, 1, (size_t)sz, fp);
                    md[got] = '\0';
                }
            }
        }
        fclose(fp);
    }
    unlink(tmp_path);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "session_id", sid);
    csilk_json_add_string(res, "markdown", md ? md : "");
    free(md);
    send_result_with_id(srv, id_node, res);
}

static csilk_json_t*
build_mcp_servers_array(const char* ws)
{
    coding_local_mcp_server_info_t items[32];
    size_t n = coding_local_mcp_list_servers(ws, items, 32);
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", items[i].name);
        csilk_json_add_string(o, "transport", items[i].transport);
        csilk_json_add_string(o, "target", items[i].target);
        csilk_json_add_bool(o, "enabled", items[i].enabled);
        csilk_json_add_int(o, "timeout_ms", items[i].timeout_ms);
        csilk_json_array_append(arr, o);
    }
    return arr;
}

static void
handle_mcp_add(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    const char* url = params ? csilk_json_get_string(params, "url") : NULL;
    const char* cmd = params ? csilk_json_get_string(params, "command") : NULL;
    const char* target = params ? csilk_json_get_string(params, "target") : NULL;
    const char* transport = params ? csilk_json_get_string(params, "transport") : NULL;
    bool is_http = (transport && strcasecmp(transport, "http") == 0) || (url && url[0]);
    const char* eff_target = is_http ? ((url && url[0]) ? url : target)
                                     : ((cmd && cmd[0]) ? cmd : target);
    if (!name || !name[0] || !eff_target || !eff_target[0]) {
        send_error_with_id(srv, id_node, -32602, "params.name and target/command/url are required");
        return;
    }
    const char* args_list[32];
    size_t      arg_cnt = 0;
    const csilk_json_t* args_arr = params ? csilk_json_get_array(params, "args") : NULL;
    if (args_arr && csilk_json_is_array(args_arr)) {
        size_t an = csilk_json_array_size(args_arr);
        for (size_t i = 0; i < an && arg_cnt < 32; i++) {
            const char* as = csilk_json_string_value(csilk_json_array_get(args_arr, i));
            if (as) args_list[arg_cnt++] = as;
        }
    }
    int timeout_ms = params ? (int)csilk_json_as_int64(csilk_json_get(params, "timeout_ms"), 15000) : 15000;
    char err_buf[256] = {0};
    if (coding_local_mcp_add_server_ex(name,
                                       eff_target,
                                       arg_cnt > 0 ? args_list : NULL,
                                       arg_cnt,
                                       is_http,
                                       NULL,
                                       0,
                                       NULL,
                                       0,
                                       timeout_ms > 0 ? timeout_ms : 15000,
                                       err_buf,
                                       sizeof(err_buf)) != 0) {
        send_error_with_id(srv, id_node, -32000, err_buf[0] ? err_buf : "failed to add MCP server");
        return;
    }
    char ws[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_array(res, "servers", build_mcp_servers_array(ws));
    send_result_with_id(srv, id_node, res);
}

static void
handle_mcp_remove(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!name || !name[0]) {
        send_error_with_id(srv, id_node, -32602, "params.name is required");
        return;
    }
    char err_buf[256] = {0};
    if (coding_local_mcp_remove_server(name, err_buf, sizeof(err_buf)) != 0) {
        send_error_with_id(srv, id_node, -32000, err_buf[0] ? err_buf : "failed to remove MCP server");
        return;
    }
    char ws[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_array(res, "servers", build_mcp_servers_array(ws));
    send_result_with_id(srv, id_node, res);
}

static void
handle_session_checkpoints(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t* arr = csilk_json_array();
    size_t        tc = srv->undo_stack.turn_count;
    for (size_t i = tc; i > 0; i--) {
        const pico_undo_turn_t* t = &srv->undo_stack.turns[i - 1];
        csilk_json_t*           o = csilk_json_object();
        csilk_json_add_int(o, "index", (int64_t)(i - 1));
        csilk_json_add_string(o, "label", t->label[0] ? t->label : "(file edits)");
        csilk_json_add_int(o, "file_count", (int64_t)t->count);
        csilk_json_add_int(o, "history_len_before", (int64_t)t->history_len_before);
        csilk_json_array_append(arr, o);
    }
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "checkpoints", arr);
    csilk_json_add_int(res, "total", (int64_t)tc);
    send_result_with_id(srv, id_node, res);
}

static void
handle_session_rewind(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    pthread_mutex_lock(&srv->state_lock);
    if (srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        send_error_with_id(srv, id_node, -32001, "cannot rewind while a turn is running");
        return;
    }
    int64_t target_raw = 0;
    if (params && csilk_json_get(params, "target_count")) {
        target_raw = csilk_json_as_int64(csilk_json_get(params, "target_count"), 0);
    } else if (params && csilk_json_get(params, "numTurns")) {
        int64_t nturns = csilk_json_as_int64(csilk_json_get(params, "numTurns"), 0);
        int64_t cur = (int64_t)srv->undo_stack.turn_count;
        target_raw = (nturns > 0 && cur > nturns) ? (cur - nturns) : 0;
    }
    size_t  target_count = target_raw > 0 ? (size_t)target_raw : 0;
    char    summary[512] = {0};
    size_t  hlen = srv->history ? csilk_json_array_size(srv->history) : 0;
    int     restored = pico_undo_rewind_to(
        &srv->undo_stack, target_count, summary, sizeof(summary), &hlen);
    if (restored > 0 && srv->history && hlen < csilk_json_array_size(srv->history)) {
        csilk_json_t* next = csilk_json_array();
        for (size_t i = 0; i < hlen; i++) {
            csilk_json_t* it = csilk_json_array_get(srv->history, i);
            if (it) {
                csilk_json_array_append(next, csilk_json_copy(it));
            }
        }
        csilk_json_free(srv->history);
        srv->history = next;
    }
    size_t mc = srv->history ? csilk_json_array_size(srv->history) : 0;
    size_t tc = srv->undo_stack.turn_count;
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_int(res, "restored", restored);
    csilk_json_add_string(res, "summary", summary);
    csilk_json_add_int(res, "turn_count", (int64_t)tc);
    csilk_json_add_int(res, "message_count", (int64_t)mc);
    send_result_with_id(srv, id_node, res);
}

static void
handle_exec_policy_check(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* cmd = params ? csilk_json_get_string(params, "command") : NULL;
    if (!cmd || !cmd[0]) {
        send_error_with_id(srv, id_node, -32602, "command is required");
        return;
    }
    bool allow_net = params ? csilk_json_as_bool(csilk_json_get(params, "allow_network"), false) : false;
    pthread_mutex_lock(&srv->state_lock);
    ai_sandbox_mode_t    sb = srv->sandbox;
    ai_approval_policy_t ap = srv->approval;
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* args = csilk_json_object();
    csilk_json_add_string(args, "command", cmd);
    csilk_json_add_bool(args, "allow_network", allow_net);
    coding_exec_policy_eval_t ev;
    coding_exec_policy_evaluate("shell_exec", args, sb, ap, NULL, &ev);
    csilk_json_free(args);

    const char* rule_str = (ev.matched_rule == AI_EXEC_RULE_ALLOW)
                               ? "allow"
                               : ((ev.matched_rule == AI_EXEC_RULE_PROMPT)
                                      ? "prompt"
                                      : ((ev.matched_rule == AI_EXEC_RULE_FORBID) ? "forbid" : "none"));
    const char* decision = (ev.matched_rule == AI_EXEC_RULE_FORBID)
                               ? "forbid"
                               : (ev.needs_approval ? "prompt" : "allow");
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "command", cmd);
    csilk_json_add_string(res, "decision", decision);
    csilk_json_add_bool(res, "needs_approval", ev.needs_approval);
    csilk_json_add_string(res, "matched_rule", rule_str);
    csilk_json_add_bool(res, "safe_readonly", ev.is_safe_readonly);
    csilk_json_add_bool(res, "dangerous", ev.is_dangerous);
    csilk_json_add_bool(res, "chained", ev.is_chained);
    csilk_json_add_string(res, "prefix_key", ev.prefix_key);
    csilk_json_add_string(res, "reason", ev.reason);
    csilk_json_add_string(res, "justification", ev.justification);
    send_result_with_id(srv, id_node, res);
}

static void
handle_mcp_toggle(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!name || !name[0]) {
        send_error_with_id(srv, id_node, -32602, "name is required");
        return;
    }
    bool enabled = params ? csilk_json_as_bool(csilk_json_get(params, "enabled"), true) : true;
    char err[256] = {0};
    if (coding_local_mcp_set_enabled(name, enabled, err, sizeof(err)) != 0) {
        send_error_with_id(srv, id_node, -32004, err[0] ? err : "failed to toggle MCP server");
        return;
    }
    handle_mcp_list(srv, id_node);
}

static void
handle_mcp_test(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!name || !name[0]) {
        send_error_with_id(srv, id_node, -32602, "name is required");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    size_t        tcnt = 0;
    char          err[256] = {0};
    bool          ok = (coding_local_mcp_test_server(ws_copy, name, &tcnt, err, sizeof(err)) == 0);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", ok);
    csilk_json_add_int(res, "tool_count", (int64_t)tcnt);
    csilk_json_add_string(res, "error", ok ? "" : (err[0] ? err : "connection failed"));
    send_result_with_id(srv, id_node, res);
}

static void
handle_features_list(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t* f = build_features_json_locked(srv);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "features", f);
    send_result_with_id(srv, id_node, res);
}

static void
handle_features_update(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!name || !name[0]) {
        send_error_with_id(srv, id_node, -32602, "name is required");
        return;
    }
    bool enabled = params ? csilk_json_as_bool(csilk_json_get(params, "enabled"), false) : false;
    char err[256] = {0};
    if (pico_coding_config_set_feature(name, enabled, false, NULL, err, sizeof(err)) != 0) {
        send_error_with_id(srv, id_node, -32602, err[0] ? err : "unknown feature");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    if (strcmp(name, "web_search") == 0) {
        srv->enable_web_search = enabled;
        srv->coding_cfg.has_web_search = true;
        srv->coding_cfg.web_search = enabled;
    } else if (strcmp(name, "hooks") == 0) {
        coding_hooks_set_enabled(enabled);
        srv->coding_cfg.has_hooks_enabled = true;
        srv->coding_cfg.hooks_enabled = enabled;
    } else if (strcmp(name, "mcp_pool") == 0) {
        coding_local_mcp_set_pool_enabled(enabled);
        srv->coding_cfg.has_mcp_pool = true;
        srv->coding_cfg.mcp_pool = enabled;
    } else if (strcmp(name, "auto_compact") == 0) {
        srv->coding_cfg.auto_compact_pct = enabled ? 80 : -1;
    } else if (strcmp(name, "bell") == 0) {
        srv->coding_cfg.has_bell = true;
        srv->coding_cfg.bell = enabled;
    } else if (strcmp(name, "thinking") == 0) {
        srv->coding_cfg.has_thinking = true;
        srv->coding_cfg.enable_thinking = enabled;
    } else if (strcmp(name, "subagents") == 0) {
        srv->coding_cfg.has_subagents_enabled = true;
        srv->coding_cfg.subagents_enabled = enabled;
    }
    csilk_json_t* f = build_features_json_locked(srv);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "features", f);
    send_result_with_id(srv, id_node, res);
}

static void
handle_hooks_list(app_server_t* srv, const csilk_json_t* id_node)
{
    ai_coding_hooks_t hk;
    coding_hooks_get(&hk);
    csilk_json_t* pre = csilk_json_array();
    csilk_json_t* pre_matchers = csilk_json_array();
    csilk_json_t* post = csilk_json_array();
    csilk_json_t* post_matchers = csilk_json_array();
    csilk_json_t* stop = csilk_json_array();
    csilk_json_t* pre_compact = csilk_json_array();
    csilk_json_t* post_compact = csilk_json_array();
    csilk_json_t* session_start = csilk_json_array();
    csilk_json_t* user_prompt_submit = csilk_json_array();
    for (size_t i = 0; i < hk.pre_tool_use_count; i++) {
        csilk_json_array_append(pre, csilk_json_string_new(hk.pre_tool_use[i]));
        csilk_json_array_append(pre_matchers, csilk_json_string_new(hk.pre_tool_matchers[i]));
    }
    for (size_t i = 0; i < hk.post_tool_use_count; i++) {
        csilk_json_array_append(post, csilk_json_string_new(hk.post_tool_use[i]));
        csilk_json_array_append(post_matchers, csilk_json_string_new(hk.post_tool_matchers[i]));
    }
    for (size_t i = 0; i < hk.stop_count; i++) {
        csilk_json_array_append(stop, csilk_json_string_new(hk.stop[i]));
    }
    for (size_t i = 0; i < hk.pre_compact_count; i++) {
        csilk_json_array_append(pre_compact, csilk_json_string_new(hk.pre_compact[i]));
    }
    for (size_t i = 0; i < hk.post_compact_count; i++) {
        csilk_json_array_append(post_compact, csilk_json_string_new(hk.post_compact[i]));
    }
    for (size_t i = 0; i < hk.session_start_count; i++) {
        csilk_json_array_append(session_start, csilk_json_string_new(hk.session_start[i]));
    }
    for (size_t i = 0; i < hk.user_prompt_submit_count; i++) {
        csilk_json_array_append(user_prompt_submit, csilk_json_string_new(hk.user_prompt_submit[i]));
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "enabled", coding_hooks_is_enabled());
    csilk_json_add_array(res, "pre_tool_use", pre);
    csilk_json_add_array(res, "pre_tool_matchers", pre_matchers);
    csilk_json_add_array(res, "post_tool_use", post);
    csilk_json_add_array(res, "post_tool_matchers", post_matchers);
    csilk_json_add_array(res, "stop", stop);
    csilk_json_add_array(res, "pre_compact", pre_compact);
    csilk_json_add_array(res, "post_compact", post_compact);
    csilk_json_add_array(res, "session_start", session_start);
    csilk_json_add_array(res, "user_prompt_submit", user_prompt_submit);
    send_result_with_id(srv, id_node, res);
}

static void
handle_sandbox_status(app_server_t* srv, const csilk_json_t* id_node)
{
    char                 ws[PATH_MAX];
    char                 trust_lvl[16] = {0};
    ai_sandbox_mode_t    sb;
    ai_approval_policy_t ap;
    bool                 net_access = false;
    bool                 restricted = false;
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    sb = srv->sandbox;
    ap = srv->approval;
    net_access = srv->coding_cfg.has_sandbox_network ? srv->coding_cfg.sandbox_network_access : false;
    restricted = srv->coding_cfg.workspace_trust_restricted;
    pthread_mutex_unlock(&srv->state_lock);
    pico_coding_config_get_trust(ws, trust_lvl, sizeof(trust_lvl));

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "sandbox_mode", ai_sandbox_mode_to_string(sb));
    csilk_json_add_string(res, "approval_policy", ai_approval_policy_to_string(ap));
    csilk_json_add_string(res, "sandbox_backend", app_effective_sandbox_backend(sb));
    csilk_json_add_bool(res, "bwrap_available", coding_bwrap_available());
    csilk_json_add_bool(res, "bwrap_unshare_pid", coding_bwrap_unshare_pid_available());
    csilk_json_add_bool(res, "landlock_available", coding_landlock_available());
    csilk_json_add_int(res, "landlock_abi", coding_landlock_abi_version());
    csilk_json_add_bool(res, "sandbox_network_access", net_access);
    csilk_json_add_string(res, "trust_level", trust_lvl[0] ? trust_lvl : "unset");
    csilk_json_add_bool(res, "restricted", restricted);
    send_result_with_id(srv, id_node, res);
}

static void
handle_model_list(app_server_t* srv, const csilk_json_t* id_node)
{
    ai_config_t*  cfg = ai_config_acquire();
    csilk_json_t* models = csilk_json_array();
    if (cfg && cfg->providers) {
        for (int i = 0; i < cfg->provider_count; i++) {
            const ai_provider_t* prov = &cfg->providers[i];
            for (int j = 0; j < prov->model_count; j++) {
                const char* m = prov->models[j];
                if (!m || !m[0]) {
                    continue;
                }
                csilk_json_t* item = csilk_json_object();
                csilk_json_add_string(item, "provider", prov->id);
                csilk_json_add_string(item, "model", m);
                csilk_json_add_int(item, "context_window", coding_compact_model_context_window(m));
                csilk_json_array_append(models, item);
            }
        }
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "default_provider", cfg ? cfg->default_provider : "");
    csilk_json_add_string(res, "default_model", cfg ? cfg->default_model : "");
    csilk_json_add_array(res, "models", models);
    csilk_json_add_array(res, "providers", build_providers_json(cfg));
    if (cfg) {
        ai_config_release(cfg);
    }
    send_result_with_id(srv, id_node, res);
}

static void
handle_command_exec(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* command = params ? csilk_json_get_string(params, "command") : NULL;
    if (!command || !command[0]) {
        send_error_with_id(srv, id_node, -32602, "command is required");
        return;
    }
    const char* cwd = params ? csilk_json_get_string(params, "cwd") : NULL;
    if (!cwd || !cwd[0]) {
        cwd = params ? csilk_json_get_string(params, "workdir") : NULL;
    }
    int timeout_ms = params ? (int)csilk_json_as_int64(csilk_json_get(params, "timeout_ms"), 30000) : 30000;
    if (timeout_ms <= 0) {
        timeout_ms = 30000;
    }
    if (coding_exec_policy_match_rule(command) == AI_EXEC_RULE_FORBID) {
        send_error_with_id(srv, id_node, -32003, "command forbidden by exec_policy");
        return;
    }

    char              ws[PATH_MAX];
    char              extra_buf[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    const char*       extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t            extra_cnt = 0;
    ai_sandbox_mode_t sb;
    bool              restricted = false;
    bool              default_net = false;
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    sb = srv->sandbox;
    restricted = srv->coding_cfg.workspace_trust_restricted;
    default_net = srv->coding_cfg.has_sandbox_network ? srv->coding_cfg.sandbox_network_access : false;
    for (size_t i = 0; i < srv->extra_writable_dir_count && i < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        snprintf(extra_buf[i], PATH_MAX, "%s", srv->extra_writable_dirs[i]);
        extra_ptrs[extra_cnt++] = extra_buf[i];
    }
    pthread_mutex_unlock(&srv->state_lock);

    const csilk_json_t* an_node = params ? csilk_json_get(params, "allow_network") : NULL;
    bool allow_net = an_node ? csilk_json_as_bool(an_node, false) : default_net;
    if (restricted || (sb == AI_SANDBOX_READ_ONLY && allow_net)) {
        allow_net = false;
    }

    coding_shell_result_t sres;
    coding_shell_run_ex(ws,
                        extra_cnt > 0 ? extra_ptrs : NULL,
                        extra_cnt,
                        cwd,
                        command,
                        sb,
                        allow_net,
                        timeout_ms,
                        NULL,
                        NULL,
                        NULL,
                        &sres);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_int(res, "exit_code", sres.exit_code);
    csilk_json_add_bool(res, "timed_out", sres.timed_out);
    csilk_json_add_bool(res, "cancelled", sres.cancelled);
    csilk_json_add_bool(res, "truncated", sres.truncated);
    csilk_json_add_string(res, "sandbox_backend", sres.sandbox_backend);
    csilk_json_add_string(res, "stdout", sres.stdout_buf ? sres.stdout_buf : "");
    csilk_json_add_string(res, "stderr", sres.stderr_buf ? sres.stderr_buf : "");
    coding_shell_result_free(&sres);
    send_result_with_id(srv, id_node, res);
}

static void
handle_session_compact(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    pthread_mutex_lock(&srv->state_lock);
    if (srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        send_error_with_id(srv, id_node, -32001, "cannot compact while a turn is running");
        return;
    }
    csilk_json_t* hcopy = csilk_json_copy(srv->history);
    char          prov[64];
    char          mod[128];
    char          ws[PATH_MAX];
    char          sid[64];
    char          plan_json[4096];
    char          touched[2048];
    int           cfg_cw = srv->coding_cfg.context_window;
    snprintf(prov, sizeof(prov), "%s", srv->coding_cfg.provider);
    snprintf(mod, sizeof(mod), "%s", srv->coding_cfg.model);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    snprintf(sid, sizeof(sid), "%s", srv->session_id);
    snprintf(plan_json, sizeof(plan_json), "%s", srv->active_plan_json);
    pico_undo_format_touched_files(&srv->undo_stack, touched, sizeof(touched));
    pthread_mutex_unlock(&srv->state_lock);

    const char*         focus = params ? csilk_json_get_string(params, "focus") : NULL;
    const csilk_json_t* llm_node = params ? csilk_json_get(params, "use_llm") : NULL;
    bool                use_llm = llm_node ? csilk_json_as_bool(llm_node, true) : true;

    coding_compact_options_t copts;
    coding_compact_options_init(&copts);
    copts.trigger = CODING_COMPACT_TRIGGER_MANUAL;
    copts.focus = (focus && focus[0]) ? focus : NULL;
    copts.provider = prov;
    copts.model = mod;
    copts.workspace_root = ws;
    copts.session_id = sid;
    copts.active_plan_json = plan_json;
    copts.modified_files_summary = touched;
    copts.context_window = cfg_cw;
    copts.keep_min_messages = 4;
    copts.allow_llm = use_llm;
    copts.run_hooks = true;

    coding_compact_result_t cres;
    memset(&cres, 0, sizeof(cres));
    if (hcopy) {
        (void)coding_compact_history(&hcopy, &copts, &cres);
    }

    int    eff_cw = coding_compact_resolve_context_window_for_model(cfg_cw, mod);
    size_t mc = 0;
    size_t est_tok = 0;
    int    last_pt = 0;
    pthread_mutex_lock(&srv->state_lock);
    if (cres.compacted && hcopy) {
        csilk_json_free(srv->history);
        srv->history = hcopy;
        hcopy = NULL;
        srv->compact_count++;
        srv->last_prompt_tokens = 0;
        pico_cli_session_meta_t smeta;
        memset(&smeta, 0, sizeof(smeta));
        snprintf(smeta.id, sizeof(smeta.id), "%s", srv->session_id);
        snprintf(smeta.title, sizeof(smeta.title), "%s", srv->session_title);
        snprintf(smeta.workspace_root, sizeof(smeta.workspace_root), "%s", srv->workspace_root);
        snprintf(smeta.provider, sizeof(smeta.provider), "%s", srv->coding_cfg.provider);
        snprintf(smeta.model, sizeof(smeta.model), "%s", srv->coding_cfg.model);
        snprintf(smeta.reasoning_effort, sizeof(smeta.reasoning_effort), "%s", srv->coding_cfg.reasoning_effort);
        smeta.sandbox = srv->sandbox;
        smeta.approval = srv->approval;
        smeta.updated_at = (int64_t)time(NULL);
        smeta.compact_count = srv->compact_count;
        smeta.last_prompt_tokens = srv->last_prompt_tokens;
        pico_cli_session_save(&smeta, srv->history);
    }
    mc = srv->history ? csilk_json_array_size(srv->history) : 0;
    est_tok = coding_compact_estimate_history_tokens(srv->history);
    last_pt = srv->last_prompt_tokens;
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_free(hcopy);

    size_t eff_tok = coding_compact_effective_context_tokens(est_tok, last_pt);
    int    ctx_pct = (int)((eff_tok * 100) / (size_t)eff_cw);
    if (ctx_pct > 100) {
        ctx_pct = 100;
    }

    if (cres.compacted) {
        emit_session_compacted(srv,
                               sid,
                               cres.trigger_name,
                               cres.strategy_name,
                               cres.messages_compacted,
                               cres.tokens_before,
                               cres.tokens_after,
                               cres.summary);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "compacted", cres.compacted);
    csilk_json_add_bool(res, "blocked_by_hook", cres.blocked_by_hook);
    csilk_json_add_string(res, "block_reason", cres.block_reason);
    csilk_json_add_string(res, "trigger", cres.trigger_name[0] ? cres.trigger_name : "manual");
    csilk_json_add_string(res, "strategy", cres.strategy_name[0] ? cres.strategy_name : "none");
    csilk_json_add_number(res, "message_count", (double)mc);
    csilk_json_add_number(res, "messages_before", (double)cres.messages_before);
    csilk_json_add_number(res, "messages_compacted", (double)cres.messages_compacted);
    csilk_json_add_number(res, "tokens_before", (double)cres.tokens_before);
    csilk_json_add_number(res, "tokens_after", (double)cres.tokens_after);
    csilk_json_add_int(res, "context_window", eff_cw);
    csilk_json_add_int(res, "context_pct", ctx_pct);
    csilk_json_add_bool(res, "used_llm", cres.strategy == CODING_COMPACT_STRATEGY_LLM);
    if (cres.summary && cres.summary[0]) {
        csilk_json_add_string(res, "summary", cres.summary);
    }
    coding_compact_result_free(&cres);
    send_result_with_id(srv, id_node, res);
}

static void
handle_session_undo(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    if (srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        send_error_with_id(srv, id_node, -32001, "cannot undo while a turn is running");
        return;
    }
    char   summary[512] = {0};
    size_t hlen = srv->history ? csilk_json_array_size(srv->history) : 0;
    int    cnt = pico_undo_pop_and_restore(&srv->undo_stack, summary, sizeof(summary), &hlen);
    if (cnt > 0 && srv->history && hlen < csilk_json_array_size(srv->history)) {
        csilk_json_t* next = csilk_json_array();
        for (size_t i = 0; i < hlen; i++) {
            csilk_json_t* it = csilk_json_array_get(srv->history, i);
            if (it) {
                csilk_json_array_append(next, csilk_json_copy(it));
            }
        }
        csilk_json_free(srv->history);
        srv->history = next;
    }
    size_t mc = srv->history ? csilk_json_array_size(srv->history) : 0;
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_number(res, "restored", (double)cnt);
    csilk_json_add_string(res, "summary", summary);
    csilk_json_add_number(res, "message_count", (double)mc);
    send_result_with_id(srv, id_node, res);
}

static void
handle_process_list(app_server_t* srv, const csilk_json_t* id_node)
{
    coding_bg_proc_info_t infos[8];
    size_t                n = coding_bg_proc_list(infos, 8);
    csilk_json_t*         arr = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "proc_id", infos[i].proc_id);
        csilk_json_add_int(o, "pid", (int64_t)infos[i].pid);
        csilk_json_add_string(o, "command", infos[i].command);
        csilk_json_add_bool(o, "running", infos[i].running);
        csilk_json_add_int(o, "exit_code", infos[i].exit_code);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "processes", arr);
    send_result_with_id(srv, id_node, res);
}

static void
handle_process_stop(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* pid = params ? csilk_json_get_string(params, "proc_id") : NULL;
    if (!pid || !pid[0]) {
        send_error_with_id(srv, id_node, -32602, "proc_id is required");
        return;
    }
    if (strcmp(pid, "all") == 0) {
        coding_bg_proc_stop_all();
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        csilk_json_add_string(res, "proc_id", "all");
        send_result_with_id(srv, id_node, res);
        return;
    }
    int  ec = -1;
    char err[256] = {0};
    if (coding_bg_proc_stop(pid, &ec, err, sizeof(err)) != 0) {
        send_error_with_id(srv, id_node, -32004, err[0] ? err : "process not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "proc_id", pid);
    csilk_json_add_int(res, "exit_code", ec);
    send_result_with_id(srv, id_node, res);
}

static csilk_json_t*
app_subagent_info_json(const coding_subagent_info_t* info)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "agent_id", info->agent_id);
    csilk_json_add_string(o, "role", info->role);
    csilk_json_add_string(o, "status", coding_subagent_status_to_string(info->status));
    csilk_json_add_string(o, "mode", ai_sandbox_mode_to_string(info->sandbox_mode));
    csilk_json_add_string(o, "task_preview", info->task_preview);
    csilk_json_add_string(o, "model", info->model_name);
    csilk_json_add_string(o, "current_tool", info->current_tool);
    csilk_json_add_int(o, "depth", info->depth);
    csilk_json_add_int(o, "max_turns", info->max_turns);
    csilk_json_add_int(o, "turns_completed", info->turns_completed);
    csilk_json_add_int(o, "iterations", info->iterations_done);
    csilk_json_add_int(o, "tool_calls", info->tool_calls_count);
    csilk_json_add_int(o, "total_tokens", info->total_tokens);
    csilk_json_add_string(o, "error", info->error);
    csilk_json_add_bool(o, "downgraded", info->downgraded);
    csilk_json_add_bool(o, "auto_routed_role", info->auto_routed_role);
    csilk_json_add_int(o, "started_at", info->started_at);
    csilk_json_add_int(o, "finished_at", info->finished_at);
    return o;
}

static csilk_json_t*
app_subagent_defs_json(const char* ws)
{
    coding_subagent_def_t defs[32];
    size_t                dn = coding_subagent_discover_defs(ws, defs, 32);
    csilk_json_t*         arr = csilk_json_array();
    for (size_t i = 0; i < dn; i++) {
        csilk_json_t* d = csilk_json_object();
        csilk_json_add_string(d, "name", defs[i].name);
        csilk_json_add_string(d, "source", defs[i].source);
        csilk_json_add_string(d, "mode", ai_sandbox_mode_to_string(defs[i].mode));
        csilk_json_add_string(d, "description", defs[i].description);
        csilk_json_add_string(d, "when_to_use", defs[i].when_to_use);
        csilk_json_add_string(d, "triggers", defs[i].triggers);
        csilk_json_add_bool(d, "auto_invoke", defs[i].auto_invoke);
        csilk_json_add_string(d, "tools", defs[i].tools);
        csilk_json_add_string(d, "model", defs[i].model);
        csilk_json_add_int(d, "max_turns", defs[i].max_turns);
        csilk_json_array_append(arr, d);
    }
    return arr;
}

static void
srv_on_subagent_event(const char*                   event_type,
                      const coding_subagent_info_t* info,
                      const char*                   detail,
                      void*                         udata)
{
    app_server_t* srv = (app_server_t*)udata;
    if (!srv || !event_type || !info) {
        return;
    }
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "event", event_type);
    csilk_json_add_string(p, "agent_id", info->agent_id);
    csilk_json_add_string(p, "role", info->role);
    csilk_json_add_string(p, "status", coding_subagent_status_to_string(info->status));
    csilk_json_add_string(p, "tool", info->current_tool);
    csilk_json_add_string(p, "detail", detail ? detail : "");
    csilk_json_add_int(p, "turns_completed", info->turns_completed);
    csilk_json_add_int(p, "iterations", info->iterations_done);
    csilk_json_add_int(p, "tool_calls", info->tool_calls_count);
    csilk_json_add_int(p, "total_tokens", info->total_tokens);
    send_notification(srv, "subagent/event", p);
}

static void
handle_subagent_list(app_server_t* srv, const csilk_json_t* id_node)
{
    char ws[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    coding_subagent_info_t infos[CODING_SUBAGENT_MAX_SLOTS];
    size_t                 n = coding_subagent_list(infos, CODING_SUBAGENT_MAX_SLOTS);
    csilk_json_t*          arr = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        csilk_json_array_append(arr, app_subagent_info_json(&infos[i]));
    }
    int max_c = 0, max_d = 0, def_t = 0;
    coding_subagent_get_limits(&max_c, &max_d, &def_t);
    const char* auto_mode_s =
        coding_subagent_auto_mode_to_string(coding_subagent_get_auto_mode());
    csilk_json_t* lim = csilk_json_object();
    csilk_json_add_int(lim, "max_concurrent", max_c);
    csilk_json_add_int(lim, "max_depth", max_d);
    csilk_json_add_int(lim, "default_max_turns", def_t);
    csilk_json_add_string(lim, "auto_mode", auto_mode_s);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "agents", arr);
    csilk_json_add_array(res, "defs", app_subagent_defs_json(ws));
    csilk_json_add_object(res, "limits", lim);
    csilk_json_add_string(res, "auto_mode", auto_mode_s);
    send_result_with_id(srv, id_node, res);
}

static void
handle_subagent_route(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* task = params ? csilk_json_get_string(params, "task") : NULL;
    if (!task || !task[0]) {
        send_error_with_id(srv, id_node, -32602, "task is required");
        return;
    }
    const char* req_am = params ? csilk_json_get_string(params, "auto_mode") : NULL;
    if (req_am && req_am[0] && !coding_subagent_auto_mode_is_valid(req_am)) {
        send_error_with_id(srv, id_node, -32602, "invalid auto_mode (expected off|auto|aggressive)");
        return;
    }

    char                 ws[PATH_MAX];
    char                 am_copy[16];
    ai_sandbox_mode_t    sb;
    ai_approval_policy_t ap;
    size_t               hcnt = 0;
    size_t               est_tok = 0;
    int                  cw = 0;
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    snprintf(am_copy,
             sizeof(am_copy),
             "%s",
             srv->coding_cfg.has_subagent_auto_mode ? srv->coding_cfg.subagent_auto_mode : "auto");
    sb = srv->sandbox;
    ap = srv->approval;
    hcnt = srv->history ? csilk_json_array_size(srv->history) : 0;
    est_tok = srv->history ? coding_compact_estimate_history_tokens(srv->history) : 0;
    cw = coding_compact_resolve_context_window_for_model(
        srv->coding_cfg.context_window, srv->coding_cfg.model);
    pthread_mutex_unlock(&srv->state_lock);

    coding_subagent_auto_mode_t eff_auto =
        (req_am && req_am[0])
            ? coding_subagent_auto_mode_from_string(req_am)
            : coding_subagent_auto_mode_from_string(am_copy);

    coding_subagent_route_input_t rin = {
        .workspace_root = ws,
        .user_prompt = task,
        .parent_sandbox = sb,
        .parent_approval = ap,
        .auto_mode = eff_auto,
        .history_msg_count = hcnt,
        .estimated_context_tokens = est_tok,
        .context_window = cw,
        .subagent_depth = 0,
    };
    coding_subagent_route_t route;
    coding_subagent_route_task(&rin, &route);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "should_delegate", route.should_delegate);
    csilk_json_add_string(res, "strategy", coding_subagent_strategy_to_string(route.strategy));
    csilk_json_add_int(res, "confidence", route.confidence);
    csilk_json_add_string(res, "recommended_role", route.recommended_role);
    csilk_json_add_string(res, "secondary_role", route.secondary_role);
    csilk_json_add_string(res, "recommended_mode", ai_sandbox_mode_to_string(route.recommended_mode));
    csilk_json_add_bool(res, "write_capable", route.write_capable);
    csilk_json_add_bool(res, "fork_context", route.fork_context);
    csilk_json_add_string(res, "matched_signals", route.matched_signals);
    csilk_json_add_string(res, "reason", route.reason);
    csilk_json_add_string(res, "auto_mode", coding_subagent_auto_mode_to_string(eff_auto));
    send_result_with_id(srv, id_node, res);
}

static void
handle_subagent_set_auto_mode(app_server_t*       srv,
                              const csilk_json_t* id_node,
                              const csilk_json_t* params)
{
    const char* mode = params ? csilk_json_get_string(params, "mode") : NULL;
    if (!mode || !mode[0] || !coding_subagent_auto_mode_is_valid(mode)) {
        send_error_with_id(srv, id_node, -32602, "mode is required (off|auto|aggressive)");
        return;
    }
    bool workspace = params ? csilk_json_as_bool(csilk_json_get(params, "workspace"), false) : false;
    coding_subagent_auto_mode_t parsed = coding_subagent_auto_mode_from_string(mode);
    const char*                 norm = coding_subagent_auto_mode_to_string(parsed);

    char ws[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    char err[256] = {0};
    if (pico_coding_config_set_subagent_auto_mode(norm, workspace, ws, err, sizeof(err)) != 0) {
        send_error_with_id(srv, id_node, -32000, err[0] ? err : "failed to persist auto_mode");
        return;
    }

    pthread_mutex_lock(&srv->state_lock);
    srv->coding_cfg.has_subagent_auto_mode = true;
    snprintf(srv->coding_cfg.subagent_auto_mode,
             sizeof(srv->coding_cfg.subagent_auto_mode),
             "%s",
             norm);
    pthread_mutex_unlock(&srv->state_lock);
    coding_subagent_set_auto_mode(parsed);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "auto_mode", norm);
    send_result_with_id(srv, id_node, res);
}

static void
handle_subagent_defs(app_server_t* srv, const csilk_json_t* id_node)
{
    char ws[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "defs", app_subagent_defs_json(ws));
    send_result_with_id(srv, id_node, res);
}

static void
handle_subagent_get(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* aid = params ? csilk_json_get_string(params, "agent_id") : NULL;
    if (!aid || !aid[0]) {
        send_error_with_id(srv, id_node, -32602, "agent_id is required");
        return;
    }
    coding_subagent_info_t info;
    char*                  summary = NULL;
    char*                  log = NULL;
    if (coding_subagent_get(aid, &info, &summary, &log) != 0) {
        send_error_with_id(srv, id_node, -32004, "agent not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "agent", app_subagent_info_json(&info));
    csilk_json_add_string(res, "summary", summary ? summary : "");
    csilk_json_add_string(res, "log", log ? log : "");
    free(summary);
    free(log);
    send_result_with_id(srv, id_node, res);
}

static void
handle_subagent_spawn(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* task = params ? csilk_json_get_string(params, "task") : NULL;
    if (!task || !task[0]) {
        send_error_with_id(srv, id_node, -32602, "task is required");
        return;
    }
    char                 ws[PATH_MAX], prov[64], model[128], eff[16];
    char*                extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t               extra_cnt = 0;
    ai_sandbox_mode_t    sb;
    ai_approval_policy_t ap;
    bool                 web_search = false;
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    snprintf(prov, sizeof(prov), "%s", srv->coding_cfg.provider);
    snprintf(model, sizeof(model), "%s", srv->coding_cfg.model);
    snprintf(eff, sizeof(eff), "%s", srv->coding_cfg.reasoning_effort);
    sb = srv->sandbox;
    ap = srv->approval;
    web_search = srv->enable_web_search;
    for (size_t i = 0; i < srv->extra_writable_dir_count && i < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        extra_ptrs[extra_cnt++] = srv->extra_writable_dirs[i];
    }
    pthread_mutex_unlock(&srv->state_lock);

    bool bg = params ? csilk_json_as_bool(csilk_json_get(params, "background"), true) : true;
    int  mt = params ? (int)csilk_json_int_value(csilk_json_get(params, "max_turns")) : 0;
    const char* req_model = params ? csilk_json_get_string(params, "model") : NULL;
    const char* req_eff = params ? csilk_json_get_string(params, "reasoning_effort") : NULL;

    coding_subagent_spawn_opts_t opts = {
        .user_id = 1,
        .task = task,
        .role = params ? csilk_json_get_string(params, "role") : NULL,
        .mode = params ? csilk_json_get_string(params, "mode") : NULL,
        .workspace_root = ws,
        .cwd = params ? csilk_json_get_string(params, "cwd") : NULL,
        .extra_writable_dirs = extra_cnt > 0 ? (const char* const*)extra_ptrs : NULL,
        .extra_writable_dir_count = extra_cnt,
        .parent_sandbox = sb,
        .parent_approval = ap,
        .max_turns = mt,
        .provider_id = prov,
        .model_name = req_model,
        .parent_model_name = model,
        .reasoning_effort = (req_eff && req_eff[0]) ? req_eff : eff,
        .enable_web_search = web_search,
        .background = bg,
    };
    coding_subagent_info_t info;
    char*                  summary = NULL;
    char                   err[256] = {0};
    if (coding_subagent_spawn(&opts, &info, bg ? NULL : &summary, err, sizeof(err)) != 0) {
        free(summary);
        send_error_with_id(srv, id_node, -32000, err[0] ? err : "failed to spawn subagent");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "agent", app_subagent_info_json(&info));
    if (summary) {
        csilk_json_add_string(res, "summary", summary);
        free(summary);
    }
    send_result_with_id(srv, id_node, res);
}

static void
handle_subagent_send(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* aid = params ? csilk_json_get_string(params, "agent_id") : NULL;
    const char* msg = params ? csilk_json_get_string(params, "message") : NULL;
    if (!aid || !aid[0] || !msg || !msg[0]) {
        send_error_with_id(srv, id_node, -32602, "agent_id and message are required");
        return;
    }
    bool wait = params ? csilk_json_as_bool(csilk_json_get(params, "wait"), false) : false;
    int  to_ms = params ? (int)csilk_json_int_value(csilk_json_get(params, "timeout_ms")) : 0;
    coding_subagent_info_t info;
    char*                  summary = NULL;
    bool                   steered = false;
    char                   err[256] = {0};
    if (coding_subagent_send(
            aid, msg, wait, to_ms, &info, wait ? &summary : NULL, &steered, err, sizeof(err)) != 0) {
        free(summary);
        send_error_with_id(srv, id_node, -32004, err[0] ? err : "failed to send to subagent");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "steered", steered);
    csilk_json_add_object(res, "agent", app_subagent_info_json(&info));
    if (summary) {
        csilk_json_add_string(res, "summary", summary);
        free(summary);
    }
    send_result_with_id(srv, id_node, res);
}

static void
handle_subagent_cancel(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* aid = params ? csilk_json_get_string(params, "agent_id") : NULL;
    if (!aid || !aid[0]) {
        send_error_with_id(srv, id_node, -32602, "agent_id is required");
        return;
    }
    char err[256] = {0};
    if (coding_subagent_cancel(aid, err, sizeof(err)) != 0) {
        send_error_with_id(srv, id_node, -32004, err[0] ? err : "agent not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "agent_id", aid);
    send_result_with_id(srv, id_node, res);
}

static void
handle_subagent_close(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* aid = params ? csilk_json_get_string(params, "agent_id") : NULL;
    if (!aid || !aid[0]) {
        send_error_with_id(srv, id_node, -32602, "agent_id is required");
        return;
    }
    char err[256] = {0};
    if (coding_subagent_close(aid, err, sizeof(err)) != 0) {
        send_error_with_id(srv, id_node, -32004, err[0] ? err : "agent not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "agent_id", aid);
    send_result_with_id(srv, id_node, res);
}

static bool
app_shell_escape_sq(const char* src, char* out, size_t cap)
{
    if (!out || cap < 3) {
        return false;
    }
    size_t pos = 0;
    out[pos++] = '\'';
    for (const char* p = src ? src : ""; *p; p++) {
        if (*p == '\'') {
            if (pos + 4 >= cap) {
                return false;
            }
            memcpy(out + pos, "'\\''", 4);
            pos += 4;
        } else {
            if (pos + 2 >= cap) {
                return false;
            }
            out[pos++] = *p;
        }
    }
    if (pos + 2 > cap) {
        return false;
    }
    out[pos++] = '\'';
    out[pos] = '\0';
    return true;
}

static void
handle_prompts_list(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    coding_prompt_meta_t items[64];
    size_t               cnt = coding_prompts_discover(ws_copy, items, 64);
    csilk_json_t*        arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", items[i].name);
        csilk_json_add_string(o, "description", items[i].description);
        csilk_json_add_string(o, "argument_hint", items[i].argument_hint);
        csilk_json_add_string(o, "source", items[i].source);
        csilk_json_add_string(o, "path", items[i].path);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "prompts", arr);
    send_result_with_id(srv, id_node, res);
}

static void
handle_session_rename(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* title = params ? csilk_json_get_string(params, "title") : NULL;
    if (!title || !title[0]) {
        send_error_with_id(srv, id_node, -32602, "title is required");
        return;
    }
    const char* sid = params ? csilk_json_get_string(params, "session_id") : NULL;
    pthread_mutex_lock(&srv->state_lock);
    char target_id[64];
    snprintf(target_id, sizeof(target_id), "%s", (sid && sid[0]) ? sid : srv->session_id);
    bool is_current = (strcmp(target_id, srv->session_id) == 0);
    if (is_current) {
        snprintf(srv->session_title, sizeof(srv->session_title), "%s", title);
    }
    pthread_mutex_unlock(&srv->state_lock);

    if (pico_cli_session_rename(target_id, title) != 0 && !is_current) {
        send_error_with_id(srv, id_node, -32004, "session not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "id", target_id);
    csilk_json_add_string(res, "title", title);
    send_result_with_id(srv, id_node, res);
}

static void
handle_session_delete(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* sid = params ? csilk_json_get_string(params, "session_id") : NULL;
    if (!sid || !sid[0]) {
        send_error_with_id(srv, id_node, -32602, "session_id is required");
        return;
    }
    if (pico_cli_session_delete(sid) != 0) {
        send_error_with_id(srv, id_node, -32004, "session not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "id", sid);
    send_result_with_id(srv, id_node, res);
}

static void
handle_turn_steer(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* msg = params ? csilk_json_get_string(params, "message") : NULL;
    if (!msg || !msg[0]) {
        send_error_with_id(srv, id_node, -32602, "message is required");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    if (!srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        send_error_with_id(srv, id_node, -32002, "no active turn to steer");
        return;
    }
    snprintf(srv->steer_buf, sizeof(srv->steer_buf), "%s", msg);
    srv->steer_pending = true;
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "queued", true);
    send_result_with_id(srv, id_node, res);
}

static void
handle_input_respond(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* req_id = params ? csilk_json_get_string(params, "request_id") : NULL;
    bool        cancelled = params ? csilk_json_as_bool(csilk_json_get(params, "cancelled"), false) : false;
    if (!req_id || !req_id[0]) {
        send_error_with_id(srv, id_node, -32602, "request_id is required");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    if (!srv->input_active || strcmp(srv->input_request_id, req_id) != 0) {
        pthread_mutex_unlock(&srv->state_lock);
        send_error_with_id(srv, id_node, -32004, "unknown or expired input request_id");
        return;
    }
    srv->input_cancelled = cancelled;
    if (!cancelled) {
        const csilk_json_t* ans = csilk_json_get(params, "answers");
        if (ans && csilk_json_is_object(ans)) {
            char* s = csilk_json_serialize(ans, NULL);
            snprintf(srv->input_answers_json, sizeof(srv->input_answers_json), "%s", s ? s : "{}");
            free(s);
        } else if (ans && csilk_json_is_string(ans)) {
            snprintf(srv->input_answers_json, sizeof(srv->input_answers_json), "%s", csilk_json_string_value(ans));
        } else {
            snprintf(srv->input_answers_json, sizeof(srv->input_answers_json), "{}");
        }
    }
    srv->input_resolved = true;
    pthread_cond_broadcast(&srv->approval_cond);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    send_result_with_id(srv, id_node, res);
}

static void
handle_workspace_files(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* query = params ? csilk_json_get_string(params, "query") : "";
    int         limit = params ? (int)csilk_json_as_int64(csilk_json_get(params, "limit"), 30) : 30;
    if (limit <= 0) limit = 30;
    if (limit > 100) limit = 100;
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    char*  items[100] = {0};
    size_t n = pico_cli_find_workspace_files(ws_copy, query ? query : "", items, (size_t)limit);
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        if (items[i]) {
            csilk_json_array_append(arr, csilk_json_string_new(items[i]));
            free(items[i]);
        }
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "files", arr);
    send_result_with_id(srv, id_node, res);
}

static void
handle_mcp_resources(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* server = params ? csilk_json_get_string(params, "server") : NULL;
    char        ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    char  err_buf[256] = {0};
    char* raw = coding_local_mcp_list_resources(ws_copy, server, err_buf, sizeof(err_buf));
    if (!raw) {
        send_error_with_id(srv, id_node, -32005, err_buf[0] ? err_buf : "failed to list MCP resources");
        return;
    }
    csilk_json_t* parsed = csilk_json_parse(raw);
    free(raw);
    send_result_with_id(srv, id_node, parsed ? parsed : csilk_json_object());
}

static void
handle_mcp_read_resource(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* server = params ? csilk_json_get_string(params, "server") : NULL;
    const char* uri = params ? csilk_json_get_string(params, "uri") : NULL;
    if (!server || !server[0] || !uri || !uri[0]) {
        send_error_with_id(srv, id_node, -32602, "server and uri are required");
        return;
    }
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    char  err_buf[256] = {0};
    char* raw = coding_local_mcp_read_resource(ws_copy, server, uri, err_buf, sizeof(err_buf));
    if (!raw) {
        send_error_with_id(srv, id_node, -32005, err_buf[0] ? err_buf : "failed to read MCP resource");
        return;
    }
    csilk_json_t* parsed = csilk_json_parse(raw);
    free(raw);
    send_result_with_id(srv, id_node, parsed ? parsed : csilk_json_object());
}

static void
handle_exec_policy_list(app_server_t* srv, const csilk_json_t* id_node)
{
    ai_exec_policy_rule_t rules[AI_MAX_EXEC_POLICY_RULES];
    size_t                cnt = coding_exec_policy_get_rules(rules, AI_MAX_EXEC_POLICY_RULES);
    csilk_json_t*         arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "prefix", rules[i].prefix);
        const char* act = rules[i].action == AI_EXEC_RULE_ALLOW ? "allow" :
                          (rules[i].action == AI_EXEC_RULE_FORBID ? "forbid" : "prompt");
        csilk_json_add_string(o, "action", act);
        if (rules[i].justification[0]) {
            csilk_json_add_string(o, "justification", rules[i].justification);
        }
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "rules", arr);
    send_result_with_id(srv, id_node, res);
}

static void
handle_exec_policy_add(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* prefix = params ? csilk_json_get_string(params, "prefix") : NULL;
    const char* act_s = params ? csilk_json_get_string(params, "action") : NULL;
    if (!prefix || !prefix[0] || !act_s || !act_s[0]) {
        send_error_with_id(srv, id_node, -32602, "prefix and action are required");
        return;
    }
    ai_exec_rule_action_t act = AI_EXEC_RULE_NONE;
    if (strcasecmp(act_s, "allow") == 0) act = AI_EXEC_RULE_ALLOW;
    else if (strcasecmp(act_s, "prompt") == 0) act = AI_EXEC_RULE_PROMPT;
    else if (strcasecmp(act_s, "forbid") == 0 || strcasecmp(act_s, "deny") == 0) act = AI_EXEC_RULE_FORBID;
    if (act == AI_EXEC_RULE_NONE) {
        send_error_with_id(srv, id_node, -32602, "action must be allow, prompt, or forbid");
        return;
    }
    char ws_copy[PATH_MAX];
    char err[256] = {0};
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    if (pico_coding_config_persist_exec_rule(prefix, act, false, ws_copy, err, sizeof(err)) != 0) {
        send_error_with_id(srv, id_node, -32000, err[0] ? err : "failed to persist rule");
        return;
    }
    pico_coding_config_t cfg;
    pico_coding_config_load(ws_copy, NULL, &cfg);
    coding_exec_policy_set_rules(cfg.exec_rules, cfg.exec_rule_count);
    handle_exec_policy_list(srv, id_node);
}

static void
handle_exec_policy_remove(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* prefix = params ? csilk_json_get_string(params, "prefix") : NULL;
    if (!prefix || !prefix[0]) {
        send_error_with_id(srv, id_node, -32602, "prefix is required");
        return;
    }
    char ws_copy[PATH_MAX];
    char err[256] = {0};
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    if (pico_coding_config_remove_exec_rule(prefix, false, ws_copy, err, sizeof(err)) != 0) {
        send_error_with_id(srv, id_node, -32004, err[0] ? err : "rule not found");
        return;
    }
    pico_coding_config_t cfg;
    pico_coding_config_load(ws_copy, NULL, &cfg);
    coding_exec_policy_set_rules(cfg.exec_rules, cfg.exec_rule_count);
    handle_exec_policy_list(srv, id_node);
}

static void
handle_review_start(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* mode = params ? csilk_json_get_string(params, "mode") : "uncommitted";
    const char* ref = params ? csilk_json_get_string(params, "ref") : NULL;
    const char* instr = params ? csilk_json_get_string(params, "instructions") : NULL;
    char        ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    char cmd[PATH_MAX * 2 + 128];
    char esc_ref[PATH_MAX];
    if (mode && strcmp(mode, "commit") == 0 && ref && ref[0]) {
        if (!app_shell_escape_sq(ref, esc_ref, sizeof(esc_ref))) {
            send_error_with_id(srv, id_node, -32602, "invalid commit ref");
            return;
        }
        snprintf(cmd, sizeof(cmd), "git show --stat --patch -- %s", esc_ref);
    } else if (mode && strcmp(mode, "base") == 0 && ref && ref[0]) {
        if (!app_shell_escape_sq(ref, esc_ref, sizeof(esc_ref))) {
            send_error_with_id(srv, id_node, -32602, "invalid base ref");
            return;
        }
        snprintf(cmd, sizeof(cmd), "git diff --stat -- %s...HEAD && git diff -- %s...HEAD", esc_ref, esc_ref);
    } else {
        snprintf(cmd, sizeof(cmd), "git status --short && git diff HEAD");
    }
    coding_shell_result_t sres;
    coding_shell_run(ws_copy, NULL, cmd, AI_SANDBOX_READ_ONLY, false, 8000, NULL, NULL, NULL, &sres);
    const char* diff = (sres.stdout_buf && sres.stdout_buf[0]) ? sres.stdout_buf : "(empty diff)";
    size_t      full_len = strlen(diff);
    bool        truncated = full_len > 48000;
    size_t      take_len = truncated ? 48000 : full_len;
    size_t      pcap = take_len + 1024;
    char*       rprompt = (char*)malloc(pcap);
    if (!rprompt) {
        coding_shell_result_free(&sres);
        send_error_with_id(srv, id_node, -32000, "out of memory");
        return;
    }
    snprintf(rprompt,
             pcap,
             "Perform a read-only code review of the changes below.%s%s\n```diff\n%.*s\n```%s",
             instr ? "\nNotes: " : "",
             instr ? instr : "",
             (int)take_len,
             diff,
             truncated ? "\n[diff truncated at 48KB; use read_file / shell_exec to inspect remaining files]" : "");
    coding_shell_result_free(&sres);

    csilk_json_t* tp = csilk_json_object();
    csilk_json_add_string(tp, "prompt", rprompt);
    csilk_json_add_string(tp, "session_id", "review");
    csilk_json_add_string(tp, "sandbox_mode", "read-only");
    free(rprompt);
    handle_turn_start(srv, id_node, tp);
    csilk_json_free(tp);
}

typedef enum {
    RPC_ASYNC_COMMAND_EXEC = 0,
    RPC_ASYNC_SESSION_COMPACT,
    RPC_ASYNC_MCP_TEST,
    RPC_ASYNC_GIT_DIFF,
    RPC_ASYNC_DOCTOR_RUN
} rpc_async_kind_t;

typedef struct {
    app_server_t*    srv;
    csilk_json_t*    id_copy;
    csilk_json_t*    params_copy;
    rpc_async_kind_t kind;
} rpc_async_job_t;

static void*
rpc_async_worker(void* arg)
{
    rpc_async_job_t* job = (rpc_async_job_t*)arg;
    app_server_t*    srv = job->srv;
    switch (job->kind) {
    case RPC_ASYNC_COMMAND_EXEC:
        handle_command_exec(srv, job->id_copy, job->params_copy);
        break;
    case RPC_ASYNC_SESSION_COMPACT:
        handle_session_compact(srv, job->id_copy, job->params_copy);
        break;
    case RPC_ASYNC_MCP_TEST:
        handle_mcp_test(srv, job->id_copy, job->params_copy);
        break;
    case RPC_ASYNC_GIT_DIFF:
        handle_git_diff(srv, job->id_copy);
        break;
    case RPC_ASYNC_DOCTOR_RUN:
        handle_doctor_run(srv, job->id_copy);
        break;
    }
    csilk_json_free(job->id_copy);
    csilk_json_free(job->params_copy);
    free(job);

    pthread_mutex_lock(&srv->state_lock);
    if (srv->active_rpc_workers > 0) {
        srv->active_rpc_workers--;
    }
    if (srv->active_rpc_workers == 0) {
        pthread_cond_broadcast(&srv->rpc_workers_cond);
    }
    pthread_mutex_unlock(&srv->state_lock);
    return NULL;
}

static void
spawn_async_rpc(app_server_t*       srv,
                const csilk_json_t* id_node,
                const csilk_json_t* params,
                rpc_async_kind_t    kind)
{
    rpc_async_job_t* job = (rpc_async_job_t*)calloc(1, sizeof(*job));
    if (!job) {
        send_error_with_id(srv, id_node, -32000, "out of memory");
        return;
    }
    job->srv = srv;
    job->id_copy = id_node ? csilk_json_copy(id_node) : NULL;
    job->params_copy = params ? csilk_json_copy(params) : NULL;
    job->kind = kind;

    pthread_mutex_lock(&srv->state_lock);
    srv->active_rpc_workers++;
    pthread_t th;
    if (pthread_create(&th, NULL, rpc_async_worker, job) != 0) {
        srv->active_rpc_workers--;
        if (srv->active_rpc_workers == 0) {
            pthread_cond_broadcast(&srv->rpc_workers_cond);
        }
        pthread_mutex_unlock(&srv->state_lock);
        csilk_json_free(job->id_copy);
        csilk_json_free(job->params_copy);
        free(job);
        send_error_with_id(srv, id_node, -32000, "failed to start rpc worker");
        return;
    }
    pthread_detach(th);
    pthread_mutex_unlock(&srv->state_lock);
}

int
pico_app_server_run(int argc, char** argv)
{
    const char*          cwd = ".";
    const char*          profile = NULL;
    const char*          extra_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t               extra_cnt = 0;
    bool                 has_sb = false;
    bool                 has_ap = false;
    ai_sandbox_mode_t    sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    ai_approval_policy_t approval = AI_APPROVAL_ON_REQUEST;
    const char*          config_path = NULL;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: pico-agent app-server [--cwd <dir>] [--add-dir <dir>] [--profile <name>] [--sandbox <mode>] [--approval <policy>] [--config <path>]\n");
            return 0;
        } else if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
            cwd = argv[++i];
        } else if (strcmp(argv[i], "--add-dir") == 0 && i + 1 < argc) {
            if (extra_cnt < AI_MAX_EXTRA_WRITABLE_DIRS) {
                extra_dirs[extra_cnt++] = argv[++i];
            } else {
                i++;
            }
        } else if ((strcmp(argv[i], "--profile") == 0 || strcmp(argv[i], "-p") == 0) && i + 1 < argc) {
            profile = argv[++i];
        } else if (strcmp(argv[i], "--sandbox") == 0 && i + 1 < argc) {
            sandbox = ai_sandbox_mode_from_string(argv[++i]);
            has_sb = true;
        } else if (strcmp(argv[i], "--approval") == 0 && i + 1 < argc) {
            approval = ai_approval_policy_from_string(argv[++i]);
            has_ap = true;
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            config_path = argv[++i];
        }
    }

    char ws_real[PATH_MAX];
    if (!realpath(cwd, ws_real)) {
        fprintf(stderr, "app-server: invalid workspace directory: %s\n", cwd);
        return 1;
    }

    char err_buf[256] = {0};
    if (pico_local_runtime_init(config_path, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "app-server: runtime init failed: %s\n", err_buf);
        return 1;
    }

    app_server_t srv;
    memset(&srv, 0, sizeof(srv));
    pthread_mutex_init(&srv.stdout_lock, NULL);
    pthread_mutex_init(&srv.state_lock, NULL);
    pthread_cond_init(&srv.approval_cond, NULL);
    pthread_cond_init(&srv.rpc_workers_cond, NULL);
    pico_cli_session_generate_id(srv.session_id, sizeof(srv.session_id));
    snprintf(srv.workspace_root, sizeof(srv.workspace_root), "%s", ws_real);
    pico_coding_config_load(ws_real, profile, &srv.coding_cfg);
    coding_exec_policy_set_rules(srv.coding_cfg.exec_rules, srv.coding_cfg.exec_rule_count);
    coding_shell_env_policy_set(&srv.coding_cfg.env_policy);
    coding_hooks_set(&srv.coding_cfg.hooks);
    if (srv.coding_cfg.has_hooks_enabled) {
        coding_hooks_set_enabled(srv.coding_cfg.hooks_enabled);
    }
    if (srv.coding_cfg.has_mcp_pool) {
        coding_local_mcp_set_pool_enabled(srv.coding_cfg.mcp_pool);
    }
    coding_subagent_set_limits(srv.coding_cfg.subagent_max_concurrent,
                               srv.coding_cfg.subagent_max_depth,
                               srv.coding_cfg.subagent_default_max_turns);
    coding_subagent_set_auto_mode(srv.coding_cfg.has_subagent_auto_mode
                                      ? coding_subagent_auto_mode_from_string(srv.coding_cfg.subagent_auto_mode)
                                      : CODING_SUBAGENT_AUTO_BALANCED);
    coding_subagent_set_event_callback(srv_on_subagent_event, &srv);
    coding_context_set_overrides(srv.coding_cfg.personality,
                                 srv.coding_cfg.developer_instructions,
                                 srv.coding_cfg.model_instructions_file);
    coding_sandbox_set_default_network_access(srv.coding_cfg.has_sandbox_network
                                                  ? srv.coding_cfg.sandbox_network_access
                                                  : false);
    coding_context_set_doc_config((size_t)(srv.coding_cfg.project_doc_max_bytes > 0
                                               ? srv.coding_cfg.project_doc_max_bytes
                                               : 0),
                                  srv.coding_cfg.project_doc_fallback_filenames,
                                  srv.coding_cfg.project_doc_fallback_count);
    coding_context_set_verbosity(srv.coding_cfg.model_verbosity);
    if (srv.coding_cfg.web_search_mode[0]) {
        ai_web_search_set_mode(srv.coding_cfg.web_search_mode);
    }
    if (profile && profile[0]) {
        snprintf(srv.profile, sizeof(srv.profile), "%s", profile);
    }
    srv.sandbox = has_sb ? sandbox : (srv.coding_cfg.has_sandbox ? srv.coding_cfg.sandbox : sandbox);
    srv.approval = has_ap ? approval : (srv.coding_cfg.has_approval ? srv.coding_cfg.approval : approval);
    srv.enable_web_search = srv.coding_cfg.has_web_search ? srv.coding_cfg.web_search : false;
    pico_undo_stack_init(&srv.undo_stack);
    for (size_t i = 0; i < srv.coding_cfg.extra_writable_dir_count && srv.extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        snprintf(srv.extra_writable_dirs[srv.extra_writable_dir_count++], PATH_MAX, "%s", srv.coding_cfg.extra_writable_dirs[i]);
    }
    for (size_t i = 0; i < extra_cnt && srv.extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        snprintf(srv.extra_writable_dirs[srv.extra_writable_dir_count++], PATH_MAX, "%s", extra_dirs[i]);
    }
    srv.history = csilk_json_array();
    ai_approval_session_cache_init(&srv.approval_cache);

    char*  line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, stdin) >= 0) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0) {
            continue;
        }
        csilk_json_t* req = csilk_json_parse(line);
        if (!req || !csilk_json_is_object(req)) {
            send_error_with_id(&srv, NULL, -32700, "parse error");
            csilk_json_free(req);
            continue;
        }
        const csilk_json_t* id_node = csilk_json_get(req, "id");
        const char*         method = csilk_json_get_string(req, "method");
        const csilk_json_t* params = csilk_json_get(req, "params");

        if (!method || !method[0]) {
            send_error_with_id(&srv, id_node, -32600, "missing method");
        } else if (strcmp(method, "initialize") == 0) {
            handle_initialize(&srv, id_node);
        } else if (strcmp(method, "workspace/set") == 0) {
            handle_workspace_set(&srv, id_node, params);
        } else if (strcmp(method, "workspace/git_diff") == 0) {
            spawn_async_rpc(&srv, id_node, NULL, RPC_ASYNC_GIT_DIFF);
        } else if (strcmp(method, "turn/start") == 0) {
            handle_turn_start(&srv, id_node, params);
        } else if (strcmp(method, "turn/steer") == 0) {
            handle_turn_steer(&srv, id_node, params);
        } else if (strcmp(method, "turn/cancel") == 0 || strcmp(method, "turn/interrupt") == 0) {
            handle_turn_cancel(&srv, id_node);
        } else if (strcmp(method, "approval/respond") == 0) {
            handle_approval_respond(&srv, id_node, params);
        } else if (strcmp(method, "input/respond") == 0) {
            handle_input_respond(&srv, id_node, params);
        } else if (strcmp(method, "workspace/files") == 0) {
            handle_workspace_files(&srv, id_node, params);
        } else if (strcmp(method, "session/reset") == 0 || strcmp(method, "thread/start") == 0) {
            handle_session_reset(&srv, id_node);
        } else if (strcmp(method, "session/list") == 0 || strcmp(method, "thread/list") == 0) {
            handle_session_list(&srv, id_node);
        } else if (strcmp(method, "session/resume") == 0 || strcmp(method, "thread/resume") == 0) {
            handle_session_resume(&srv, id_node, params);
        } else if (strcmp(method, "session/fork") == 0 || strcmp(method, "thread/fork") == 0) {
            handle_session_fork(&srv, id_node, params);
        } else if (strcmp(method, "skills/list") == 0) {
            handle_skills_list(&srv, id_node);
        } else if (strcmp(method, "prompts/list") == 0) {
            handle_prompts_list(&srv, id_node);
        } else if (strcmp(method, "session/rename") == 0) {
            handle_session_rename(&srv, id_node, params);
        } else if (strcmp(method, "session/delete") == 0) {
            handle_session_delete(&srv, id_node, params);
        } else if (strcmp(method, "exec_policy/list") == 0) {
            handle_exec_policy_list(&srv, id_node);
        } else if (strcmp(method, "exec_policy/add") == 0) {
            handle_exec_policy_add(&srv, id_node, params);
        } else if (strcmp(method, "exec_policy/remove") == 0) {
            handle_exec_policy_remove(&srv, id_node, params);
        } else if (strcmp(method, "mcp/list") == 0) {
            handle_mcp_list(&srv, id_node);
        } else if (strcmp(method, "config/read") == 0) {
            handle_config_read(&srv, id_node);
        } else if (strcmp(method, "config/update") == 0) {
            handle_config_update(&srv, id_node, params);
        } else if (strcmp(method, "config/trust") == 0) {
            handle_config_trust(&srv, id_node, params);
        } else if (strcmp(method, "doctor/run") == 0) {
            spawn_async_rpc(&srv, id_node, NULL, RPC_ASYNC_DOCTOR_RUN);
        } else if (strcmp(method, "session/search") == 0) {
            handle_session_search(&srv, id_node, params);
        } else if (strcmp(method, "session/export") == 0) {
            handle_session_export(&srv, id_node, params);
        } else if (strcmp(method, "mcp/add") == 0) {
            handle_mcp_add(&srv, id_node, params);
        } else if (strcmp(method, "mcp/remove") == 0) {
            handle_mcp_remove(&srv, id_node, params);
        } else if (strcmp(method, "session/compact") == 0 || strcmp(method, "thread/compact/start") == 0) {
            spawn_async_rpc(&srv, id_node, params, RPC_ASYNC_SESSION_COMPACT);
        } else if (strcmp(method, "session/undo") == 0) {
            handle_session_undo(&srv, id_node);
        } else if (strcmp(method, "session/checkpoints") == 0) {
            handle_session_checkpoints(&srv, id_node);
        } else if (strcmp(method, "session/rewind") == 0 || strcmp(method, "thread/rollback") == 0) {
            handle_session_rewind(&srv, id_node, params);
        } else if (strcmp(method, "exec_policy/check") == 0) {
            handle_exec_policy_check(&srv, id_node, params);
        } else if (strcmp(method, "mcp/toggle") == 0) {
            handle_mcp_toggle(&srv, id_node, params);
        } else if (strcmp(method, "mcp/test") == 0) {
            spawn_async_rpc(&srv, id_node, params, RPC_ASYNC_MCP_TEST);
        } else if (strcmp(method, "mcp/resources") == 0) {
            handle_mcp_resources(&srv, id_node, params);
        } else if (strcmp(method, "mcp/read_resource") == 0) {
            handle_mcp_read_resource(&srv, id_node, params);
        } else if (strcmp(method, "features/list") == 0) {
            handle_features_list(&srv, id_node);
        } else if (strcmp(method, "features/update") == 0) {
            handle_features_update(&srv, id_node, params);
        } else if (strcmp(method, "hooks/list") == 0) {
            handle_hooks_list(&srv, id_node);
        } else if (strcmp(method, "sandbox/status") == 0) {
            handle_sandbox_status(&srv, id_node);
        } else if (strcmp(method, "model/list") == 0) {
            handle_model_list(&srv, id_node);
        } else if (strcmp(method, "command/exec") == 0) {
            spawn_async_rpc(&srv, id_node, params, RPC_ASYNC_COMMAND_EXEC);
        } else if (strcmp(method, "process/list") == 0) {
            handle_process_list(&srv, id_node);
        } else if (strcmp(method, "process/stop") == 0) {
            handle_process_stop(&srv, id_node, params);
        } else if (strcmp(method, "subagent/list") == 0) {
            handle_subagent_list(&srv, id_node);
        } else if (strcmp(method, "subagent/defs") == 0) {
            handle_subagent_defs(&srv, id_node);
        } else if (strcmp(method, "subagent/get") == 0) {
            handle_subagent_get(&srv, id_node, params);
        } else if (strcmp(method, "subagent/spawn") == 0) {
            handle_subagent_spawn(&srv, id_node, params);
        } else if (strcmp(method, "subagent/send") == 0) {
            handle_subagent_send(&srv, id_node, params);
        } else if (strcmp(method, "subagent/cancel") == 0) {
            handle_subagent_cancel(&srv, id_node, params);
        } else if (strcmp(method, "subagent/close") == 0) {
            handle_subagent_close(&srv, id_node, params);
        } else if (strcmp(method, "subagent/route") == 0) {
            handle_subagent_route(&srv, id_node, params);
        } else if (strcmp(method, "subagent/auto_mode") == 0) {
            handle_subagent_set_auto_mode(&srv, id_node, params);
        } else if (strcmp(method, "review/start") == 0) {
            handle_review_start(&srv, id_node, params);
        } else if (strcmp(method, "shutdown") == 0) {
            pthread_mutex_lock(&srv.state_lock);
            srv.shutdown_requested = true;
            srv.turn_cancel = true;
            pthread_cond_broadcast(&srv.approval_cond);
            pthread_mutex_unlock(&srv.state_lock);
            csilk_json_t* res = csilk_json_object();
            csilk_json_add_bool(res, "ok", true);
            send_result_with_id(&srv, id_node, res);
            csilk_json_free(req);
            break;
        } else {
            send_error_with_id(&srv, id_node, -32601, "method not found");
        }
        csilk_json_free(req);
    }

    free(line);
    pthread_mutex_lock(&srv.state_lock);
    srv.shutdown_requested = true;
    srv.turn_cancel = true;
    pthread_cond_broadcast(&srv.approval_cond);
    pthread_mutex_unlock(&srv.state_lock);

    for (int i = 0; i < 40; i++) {
        pthread_mutex_lock(&srv.state_lock);
        bool running = srv.turn_running;
        pthread_mutex_unlock(&srv.state_lock);
        if (!running) {
            break;
        }
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 50000000L};
        nanosleep(&ts, NULL);
    }

    {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += 5;
        pthread_mutex_lock(&srv.state_lock);
        while (srv.active_rpc_workers > 0) {
            if (pthread_cond_timedwait(&srv.rpc_workers_cond, &srv.state_lock, &deadline) == ETIMEDOUT) {
                break;
            }
        }
        pthread_mutex_unlock(&srv.state_lock);
    }

    coding_subagent_set_event_callback(NULL, NULL);
    coding_subagent_shutdown_all();
    csilk_json_free(srv.history);
    pico_undo_stack_free(&srv.undo_stack);
    ai_approval_session_cache_free(&srv.approval_cache);
    pthread_cond_destroy(&srv.rpc_workers_cond);
    pthread_cond_destroy(&srv.approval_cond);
    pthread_mutex_destroy(&srv.state_lock);
    pthread_mutex_destroy(&srv.stdout_lock);
    pico_local_runtime_shutdown();
    return 0;
}

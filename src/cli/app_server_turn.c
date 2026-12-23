#include "cli/app_server_priv.h"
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
    app_srv_send_notification(job->srv, "turn/delta", p);
}

static void
srv_on_thinking_chunk(const char* chunk, void* udata)
{
    turn_job_t* job = (turn_job_t*)udata;
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_string(p, "content", chunk ? chunk : "");
    app_srv_send_notification(job->srv, "turn/thinking", p);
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
    app_srv_send_notification(job->srv, "tool/call", p);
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
    app_srv_send_notification(job->srv, "tool/output", p);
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
    app_srv_emit_session_compacted(srv, job->session_id, trigger, strategy, messages_compacted, tokens_before, tokens_after, summary);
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
    app_srv_send_notification(job->srv, "plan/updated", p);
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
    app_srv_send_notification(job->srv, "tool/result", p);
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
    turn_job_t*   job = (turn_job_t*)udata;
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", job->session_id);
    csilk_json_add_number(p, "attempt", (double)attempt);
    csilk_json_add_number(p, "max_retries", (double)max_retries);
    csilk_json_add_number(p, "delay_ms", (double)delay_ms);
    csilk_json_add_string(p, "reason", reason ? reason : "");
    app_srv_send_notification(job->srv, "turn/retry", p);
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
    app_srv_send_notification(job->srv, "turn/error", p);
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
    app_srv_send_notification(srv, "turn/done", p);
}

static void*
turn_worker_thread(void* arg)
{
    turn_job_t*   job = (turn_job_t*)arg;
    app_server_t* srv = job->srv;

    csilk_json_t* started = csilk_json_object();
    csilk_json_add_string(started, "session_id", job->session_id);
    csilk_json_add_string(started, "workspace_root", job->workspace_root);
    app_srv_send_notification(srv, "turn/started", started);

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
            app_srv_emit_session_compacted(srv,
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
        app_srv_send_notification(srv, "turn/error", ep);
        free(prompt_hook_ctx);
        pthread_mutex_lock(&srv->state_lock);
        srv->turn_running = false;
        pthread_mutex_unlock(&srv->state_lock);
        csilk_json_t* dp = csilk_json_object();
        csilk_json_add_string(dp, "session_id", job->session_id);
        csilk_json_add_string(dp, "finish_reason", "blocked_by_hook");
        app_srv_send_notification(srv, "turn/done", dp);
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
            app_srv_send_notification(srv, "turn/error", wp);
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

void
app_srv_handle_turn_start(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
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
        app_srv_send_error_with_id(srv, id_node, -32602, "prompt is required");
        return;
    }

    pthread_mutex_lock(&srv->state_lock);
    if (srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        free(input_prompt_owned);
        app_srv_send_error_with_id(srv, id_node, -32001, "a turn is already running");
        return;
    }

    turn_job_t* job = (turn_job_t*)calloc(1, sizeof(*job));
    if (!job) {
        pthread_mutex_unlock(&srv->state_lock);
        free(input_prompt_owned);
        app_srv_send_error_with_id(srv, id_node, -32000, "out of memory");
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
        app_srv_send_error_with_id(srv, id_node, -32000, "out of memory");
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
        app_srv_send_error_with_id(srv, id_node, -32000, "failed to start worker thread");
        return;
    }
    pthread_detach(srv->turn_thread);
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "accepted", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_turn_cancel(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    srv->turn_cancel = true;
    pthread_cond_broadcast(&srv->approval_cond);
    pthread_mutex_unlock(&srv->state_lock);
    (void)coding_subagent_cancel("all", NULL, 0);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "cancelled", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_approval_respond(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* req_id = params ? csilk_json_get_string(params, "request_id") : NULL;
    const char* dec_s = params ? csilk_json_get_string(params, "decision") : NULL;
    const char* feedback = params ? csilk_json_get_string(params, "feedback") : NULL;
    if (!req_id || !req_id[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "request_id is required");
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
        app_srv_send_error_with_id(srv, id_node, -32004, "approval request not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_turn_steer(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* msg = params ? csilk_json_get_string(params, "message") : NULL;
    if (!msg || !msg[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "message is required");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    if (!srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        app_srv_send_error_with_id(srv, id_node, -32002, "no active turn to steer");
        return;
    }
    snprintf(srv->steer_buf, sizeof(srv->steer_buf), "%s", msg);
    srv->steer_pending = true;
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "queued", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_input_respond(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* req_id = params ? csilk_json_get_string(params, "request_id") : NULL;
    bool        cancelled = params ? csilk_json_as_bool(csilk_json_get(params, "cancelled"), false) : false;
    if (!req_id || !req_id[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "request_id is required");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    if (!srv->input_active || strcmp(srv->input_request_id, req_id) != 0) {
        pthread_mutex_unlock(&srv->state_lock);
        app_srv_send_error_with_id(srv, id_node, -32004, "unknown or expired input request_id");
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
    app_srv_send_result_with_id(srv, id_node, res);
}

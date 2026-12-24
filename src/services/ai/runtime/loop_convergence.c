/**
 * @file loop_convergence.c
 * @brief AI Runtime main loop: Agent loop state machine, budget convergence calls, partial text persistence.
 */
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/fast_json.h"
#include "services/ai/runtime/session.h"
#include "services/ai/memory/memory.h"
#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/summary.h"
#include "services/ai/policy/policy.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/mcp/mcp_bridge.h"
#include "services/ai/ai_tools.h"
#include "services/ai/ai_service.h"
#include "domain/ai/rules.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "infrastructure/repositories/skill_repo_impl.h"
#include "common/db.h"
#include "common/sse_async.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* -------------------------------------------------------------------------- */
/* Budget convergence call                                                                 */
/* -------------------------------------------------------------------------- */

int
loop_effective_max_tokens(bool is_openai_driver, int requested_max_tokens)
{
    /* cmod v0.1.0 serializes max_tokens / max_completion_tokens as integer
     * via yyjson_mut_obj_add_int(), so OpenAI-compatible drivers no longer
     * need the legacy csilk v1.4.0 float-format workaround. */
    (void)is_openai_driver;
    return requested_max_tokens > 0 ? requested_max_tokens : 0;
}

static bool loop_append_user_notice(csilk_ai_message_t** msgs_ptr, size_t* mc_ptr, const char* text);

bool
loop_execute_budget_wrap(csilk_db_pool_t*              pool,
                         ai_runtime_context_t*         ctx,
                         loop_exec_env_t*              env,
                         csilk_ai_t*                   ai_inst,
                         const char*                   model,
                         bool                          is_openai_driver,
                         csilk_ai_message_t**          msgs_pptr,
                         size_t*                       mc_ptr,
                         int                           http_timeout_ms,
                         double                        eff_price_in,
                         double                        eff_price_out,
                         const char*                   limit_reason,
                         loop_stream_bridge_t*         bridge,
                         csilk_json_t*                 tc_record,
                         const ai_runtime_callbacks_t* cbs,
                         void*                         user_data,
                         ai_runtime_status_t*          status)
{
    /* Skip the convergence call when cancellation is already set, to avoid making extra model requests in a cancelled state */
    if (!msgs_pptr || !mc_ptr || (ctx->cancel_token && *(ctx->cancel_token))) {
        return false;
    }
    if (bridge->accumulated) {
        bridge->accumulated[0] = '\0';
        bridge->accumulated_len = 0;
    }
    if (bridge->thinking_accumulated) {
        bridge->thinking_accumulated[0] = '\0';
        bridge->thinking_accumulated_len = 0;
    }
    char wrap_notice[768];
    snprintf(wrap_notice,
             sizeof(wrap_notice),
             "[Runtime notice] Execution limit reached (%s). Tools are now disabled for this final "
             "response. Do NOT attempt any tool calls. Concisely summarize: (1) what you have "
             "inspected or completed so far, (2) what remains unfinished, and (3) concrete next "
             "steps so the user can continue.",
             (limit_reason && limit_reason[0]) ? limit_reason : "execution budget reached");
    (void)loop_append_user_notice(msgs_pptr, mc_ptr, wrap_notice);

    csilk_ai_chat_request_t wrap_req = {
        .model = model,
        .messages = *msgs_pptr,
        .message_count = *mc_ptr,
        .temperature = ctx->temperature,
        .top_p = ctx->top_p,
        .max_tokens = loop_effective_max_tokens(is_openai_driver, ctx->max_tokens),
        .stream = (!ctx->disable_stream && cbs && cbs->on_text_chunk) ? 1 : 0,
        .on_chunk = loop_stream_on_text_chunk,
        .on_reasoning_chunk = loop_stream_on_thinking_chunk,
        .user_data = bridge,
        .tools = NULL,
        .tool_count = 0,
        .tool_choice = NULL,
        .reasoning_effort = ctx->reasoning_effort[0] ? ctx->reasoning_effort : NULL,
        .has_enable_thinking = ctx->has_enable_thinking,
        .enable_thinking = ctx->enable_thinking,
        .timeout_ms = http_timeout_ms,
    };
    csilk_ai_chat_response_t wrap_res = {0};
    int                      wrap_max_retries = loop_effective_max_retries(ctx);
    if (wrap_max_retries > 2) {
        wrap_max_retries = 2;
    }
    ai_cmodel_chat_ext_t wrap_ext = {
        .prompt_cache_key = (env && env->prompt_cache_key[0]) ? env->prompt_cache_key : NULL,
        .service_tier = ctx->service_tier[0] ? ctx->service_tier : NULL,
        .text_verbosity = ctx->model_verbosity[0] ? ctx->model_verbosity : NULL,
        .reasoning_summary = ctx->reasoning_summary[0] ? ctx->reasoning_summary : NULL,
        .enable_prompt_cache = (!ctx->disable_prompt_cache),
        .responses_store = (env && env->is_responses_driver && !ctx->disable_responses_chaining),
    };
    int wrap_rc = loop_chat_with_retry(ai_inst,
                                       &wrap_req,
                                       &wrap_res,
                                       &wrap_ext,
                                       ctx,
                                       env,
                                       bridge,
                                       cbs,
                                       user_data,
                                       msgs_pptr,
                                       mc_ptr,
                                       true,
                                       wrap_max_retries);
    double                   wrap_cost = 0.0;
    double                   wrap_cached_price = env ? env->eff_price_cached_in : eff_price_in;
    mf_ai_rule_calculate_token_cost_ex(wrap_res.prompt_tokens,
                                       wrap_ext.cached_tokens,
                                       wrap_res.completion_tokens,
                                       eff_price_in,
                                       wrap_cached_price,
                                       eff_price_out,
                                       &wrap_cost);
    ai_runtime_limits_record_tokens_ex(&ctx->stats,
                                       wrap_res.prompt_tokens,
                                       wrap_ext.cached_tokens,
                                       wrap_res.completion_tokens,
                                       wrap_ext.reasoning_tokens,
                                       wrap_cost);
    const char* wrap_text =
        (wrap_res.content && wrap_res.content[0]) ? wrap_res.content : bridge->accumulated;

    /* Thinking models may output only reasoning_content without body text on the convergence call; retry once with thinking disabled */
    if (wrap_rc == 0 && (!wrap_text || !wrap_text[0]) &&
        !(ctx->cancel_token && *(ctx->cancel_token))) {
        csilk_ai_chat_response_free(&wrap_res);
        memset(&wrap_res, 0, sizeof(wrap_res));
        if (bridge->accumulated) {
            bridge->accumulated[0] = '\0';
            bridge->accumulated_len = 0;
        }
        if (bridge->thinking_accumulated) {
            bridge->thinking_accumulated[0] = '\0';
            bridge->thinking_accumulated_len = 0;
        }
        wrap_req.messages = *msgs_pptr;
        wrap_req.message_count = *mc_ptr;
        wrap_req.has_enable_thinking = true;
        wrap_req.enable_thinking = false;
        wrap_req.reasoning_effort = NULL;
        memset(&wrap_ext, 0, sizeof(wrap_ext));
        wrap_ext.prompt_cache_key = (env && env->prompt_cache_key[0]) ? env->prompt_cache_key : NULL;
        wrap_ext.service_tier = ctx->service_tier[0] ? ctx->service_tier : NULL;
        wrap_ext.text_verbosity = ctx->model_verbosity[0] ? ctx->model_verbosity : NULL;
        wrap_ext.reasoning_summary = ctx->reasoning_summary[0] ? ctx->reasoning_summary : NULL;
        wrap_ext.enable_prompt_cache = (!ctx->disable_prompt_cache);
        wrap_rc = loop_chat_with_retry(ai_inst,
                                       &wrap_req,
                                       &wrap_res,
                                       &wrap_ext,
                                       ctx,
                                       env,
                                       bridge,
                                       cbs,
                                       user_data,
                                       msgs_pptr,
                                       mc_ptr,
                                       true,
                                       1);
        double retry_cost = 0.0;
        mf_ai_rule_calculate_token_cost_ex(wrap_res.prompt_tokens,
                                           wrap_ext.cached_tokens,
                                           wrap_res.completion_tokens,
                                           eff_price_in,
                                           wrap_cached_price,
                                           eff_price_out,
                                           &retry_cost);
        ai_runtime_limits_record_tokens_ex(&ctx->stats,
                                           wrap_res.prompt_tokens,
                                           wrap_ext.cached_tokens,
                                           wrap_res.completion_tokens,
                                           wrap_ext.reasoning_tokens,
                                           retry_cost);
        wrap_text =
            (wrap_res.content && wrap_res.content[0]) ? wrap_res.content : bridge->accumulated;
    }

    bool success = false;
    if (wrap_rc == 0 && wrap_text && wrap_text[0]) {
        if (!wrap_req.stream && cbs && cbs->on_text_chunk) {
            cbs->on_text_chunk(wrap_text, user_data);
        }
        snprintf(ctx->stats.finish_reason, sizeof(ctx->stats.finish_reason), "budget");
        ai_runtime_status_set(status, AI_RUNTIME_ERR_OK, "OK", NULL);
        const char* mem_refs_s =
            ctx->metadata ? csilk_json_get_string(ctx->metadata, "_memory_refs_json") : NULL;
        loop_persist_assistant_message(
            pool,
            ctx->session_id,
            model,
            wrap_text,
            (bridge->thinking_accumulated && bridge->thinking_accumulated[0])
                ? bridge->thinking_accumulated
                : NULL,
            tc_record,
            mem_refs_s,
            cbs,
            user_data);
        success = true;
    }
    csilk_ai_chat_response_free(&wrap_res);
    return success;
}


static bool
loop_tool_result_is_env_blocker(const char* content)
{
    if (!content || !content[0]) {
        return false;
    }
    return strstr(content, "NewConnectionError") != NULL ||
           strstr(content, "NameResolutionError") != NULL ||
           strstr(content, "Temporary failure in name resolution") != NULL ||
           strstr(content, "Could not resolve host") != NULL ||
           strstr(content, "Network is unreachable") != NULL ||
           strstr(content, "not writable by the current user") != NULL ||
           strstr(content, "externally-managed-environment") != NULL ||
           strstr(content, "No module named pip") != NULL ||
           strstr(content, "cannot perform this operation unless you are root") != NULL ||
           strstr(content, "Read-only file system") != NULL;
}

static bool
loop_tool_result_is_error(const char* content)
{
    if (!content || !content[0]) {
        return false;
    }
    if (strstr(content, "\"error\"") != NULL) {
        return true;
    }
    const char* ec = strstr(content, "\"exit_code\":");
    if (ec) {
        ec += strlen("\"exit_code\":");
        while (*ec == ' ' || *ec == '\t') {
            ec++;
        }
        if (*ec != '0' || isdigit((unsigned char)ec[1])) {
            return true;
        }
    }
    return false;
}

static uint64_t
loop_turn_calls_signature(const csilk_ai_tool_call_t* calls, size_t n_calls)
{
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n_calls; i++) {
        const char* p = calls[i].name ? calls[i].name : "";
        while (*p) {
            h ^= (unsigned char)*p++;
            h *= 1099511628211ULL;
        }
        h ^= 0x1e;
        h *= 1099511628211ULL;
        p = calls[i].arguments ? calls[i].arguments : "";
        while (*p) {
            h ^= (unsigned char)*p++;
            h *= 1099511628211ULL;
        }
        h ^= 0x1f;
        h *= 1099511628211ULL;
    }
    return h;
}

static bool
loop_append_user_notice(csilk_ai_message_t** msgs_ptr, size_t* mc_ptr, const char* text)
{
    if (!msgs_ptr || !mc_ptr || !text || !text[0]) {
        return false;
    }
    csilk_ai_message_t* grown =
        (csilk_ai_message_t*)realloc(*msgs_ptr, sizeof(csilk_ai_message_t) * (*mc_ptr + 1));
    if (!grown) {
        return false;
    }
    char* copy = strdup(text);
    if (!copy) {
        *msgs_ptr = grown;
        return false;
    }
    *msgs_ptr = grown;
    (*msgs_ptr)[(*mc_ptr)++] = (csilk_ai_message_t){
        .role = "user",
        .content = copy,
        .tool_call_id = NULL,
        .tool_calls = NULL,
        .tool_call_count = 0,
    };
    return true;
}


static void
loop_maybe_compact_mid_turn(ai_runtime_context_t*         ctx,
                            loop_exec_env_t*              env,
                            int*                          full_compacts_done,
                            const ai_runtime_callbacks_t* cbs,
                            void*                         user_data)
{
    if (!ctx || !env || !env->msgs || env->mc == 0 || !ctx->enable_coding_tools) {
        return;
    }
    int pct_th = coding_compact_resolve_threshold_pct(ctx->auto_compact_pct);
    if (pct_th < 0) {
        return;
    }
    int    ctx_win = coding_compact_resolve_context_window_for_model(
        ctx->context_window, env->model ? env->model : ctx->model_name);
    size_t est_tok = coding_compact_estimate_ai_messages_tokens(env->msgs, env->mc);
    size_t eff_tok = coding_compact_effective_context_tokens(est_tok, ctx->stats.last_prompt_tokens);

    size_t byte_th = (size_t)ctx_win * 3;
    const char* env_th = getenv("PICO_AGENT_COMPACT_BYTES");
    if (env_th && env_th[0]) {
        long v = atol(env_th);
        if (v >= 8192) {
            byte_th = (size_t)v;
        }
    }
    size_t total_bytes = 0;
    for (size_t i = 0; i < env->mc; i++) {
        if (env->msgs[i].content) {
            total_bytes += strlen(env->msgs[i].content);
        }
    }

    int soft_pct = (pct_th > 20) ? (pct_th - 10) : 50;
    if (eff_tok >= (size_t)ctx_win * (size_t)soft_pct / 100 || total_bytes > byte_th) {
        size_t bytes_saved = 0;
        size_t pruned = coding_compact_micro_ai_messages(env->msgs, env->mc, 6, 2048, &bytes_saved);
        if (pruned > 0) {
            env->active_response_id[0] = '\0';
            env->chained_msg_idx = 0;
            size_t new_est = coding_compact_estimate_ai_messages_tokens(env->msgs, env->mc);
            ctx->stats.last_prompt_tokens =
                coding_compact_adjust_prompt_tokens(ctx->stats.last_prompt_tokens, est_tok, new_est);
            if (cbs && cbs->on_compact) {
                cbs->on_compact("mid_turn", "micro", pruned, est_tok, new_est, NULL, user_data);
            }
            est_tok = new_est;
            eff_tok = coding_compact_effective_context_tokens(est_tok, ctx->stats.last_prompt_tokens);
        }
    }

    if (eff_tok >= (size_t)ctx_win * (size_t)pct_th / 100 &&
        full_compacts_done && *full_compacts_done < 3) {
        coding_compact_options_t copts;
        coding_compact_options_init(&copts);
        copts.trigger = CODING_COMPACT_TRIGGER_MID_TURN;
        copts.provider = (env->prov && env->prov->id[0]) ? env->prov->id : ctx->provider_id;
        copts.model = env->model ? env->model : ctx->model_name;
        copts.workspace_root = ctx->workspace_root;
        copts.session_id = ctx->compact_session_id;
        copts.active_plan_json = ctx->active_plan_json;
        copts.context_window = ctx_win;
        copts.auto_compact_pct = pct_th;
        copts.keep_min_messages = 4;
        copts.allow_llm = true;
        copts.run_hooks = true;
        copts.cancel_token = ctx->cancel_token;

        coding_compact_result_t cres;
        if (coding_compact_ai_messages(&env->msgs, &env->mc, &copts, &cres) == 0 && cres.compacted) {
            (*full_compacts_done)++;
            env->had_full_compact = true;
            snprintf(env->last_compact_trigger,
                     sizeof(env->last_compact_trigger),
                     "%s",
                     cres.trigger_name);
            snprintf(env->last_compact_strategy,
                     sizeof(env->last_compact_strategy),
                     "%s",
                     cres.strategy_name);
            env->last_compact_messages = cres.messages_compacted;
            env->last_compact_tokens_before = cres.tokens_before;
            env->last_compact_tokens_after = cres.tokens_after;
            ctx->stats.last_prompt_tokens = 0;
            ctx->stats.last_cached_tokens = 0;
            env->active_response_id[0] = '\0';
            env->chained_msg_idx = 0;
            if (cbs && cbs->on_compact) {
                cbs->on_compact(cres.trigger_name,
                                cres.strategy_name,
                                cres.messages_compacted,
                                cres.tokens_before,
                                cres.tokens_after,
                                cres.summary,
                                user_data);
            }
        }
        coding_compact_result_free(&cres);
    }
}


ai_runtime_status_t
ai_runtime_execute_stream(csilk_db_pool_t*              pool,
                          ai_runtime_context_t*         ctx,
                          const ai_runtime_callbacks_t* cbs,
                          void*                         user_data)
{
    ai_runtime_status_t status = {0};

    /* 1. Environment setup (argument validation, LLM driver init, tool assembly, message prep, trace init) */
    loop_exec_env_t env;
    status = loop_prepare_env(ctx, cbs, user_data, &env);
    if (status.code != AI_RUNTIME_ERR_OK) {
        return status;
    }

    loop_stream_bridge_t bridge = {
        .cbs = cbs,
        .user_data = user_data,
        .cancel_token = ctx->cancel_token,
        .accumulated = NULL,
        .accumulated_len = 0,
        .accumulated_cap = 0,
        .thinking_accumulated = NULL,
        .thinking_accumulated_len = 0,
        .thinking_accumulated_cap = 0,
    };

    /* Tool call persistence records */
    csilk_json_t* tc_record = csilk_json_array();

    struct timespec start_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);

    int max_turns = (ctx->limits.max_iterations > 0) ? ctx->limits.max_iterations : 10;
    if (ctx->enable_coding_tools) {
        if (ctx->limits.max_iterations <= 0 || ctx->limits.max_iterations == 10) {
            max_turns = AI_CODING_DEFAULT_MAX_TURNS;
            ctx->limits.max_iterations = max_turns;
        }
        if (ctx->limits.token_budget == 32768) {
            ctx->limits.token_budget = 0;
        }
        if (ctx->limits.tool_budget == 15) {
            int min_tb = max_turns * 6;
            ctx->limits.tool_budget = min_tb > 120 ? min_tb : 120;
        }
    }
    int got_text = 0;
    int model_call_failed = 0;
    int full_compacts_done = 0;
    int empty_recoveries = 0;
    uint64_t last_err_sig = 0;
    int consecutive_same_err = 0;
    int consecutive_all_err_turns = 0;
    int doom_nudges = 0;
    int env_blocker_hits = 0;
    int env_nudges = 0;
    bool budget_warned = false;
    snprintf(ctx->stats.finish_reason, sizeof(ctx->stats.finish_reason), "stop");

    /* Same-argument tool call deduplication table within a single run */
    uint64_t seen_hashes[LOOP_DUP_CALL_SLOTS];
    size_t   seen_count = 0;

    /* Agent loop core state machine */
    while (!got_text && ctx->stats.iterations_done < max_turns) {
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        int64_t elapsed_ms = (now_ts.tv_sec - start_ts.tv_sec) * 1000 +
                             (now_ts.tv_nsec - start_ts.tv_nsec) / 1000000;
        ctx->stats.elapsed_ms = elapsed_ms;

        /* A. Pre-turn budget and cancellation checks */
        if (!ai_runtime_limits_check_pre_turn(
                &ctx->limits, &ctx->stats, ctx->cancel_token, elapsed_ms, &status)) {
            break;
        }
        if (ctx->enable_coding_tools) {
            loop_maybe_compact_mid_turn(ctx, &env, &full_compacts_done, cbs, user_data);
        }

        /* Reset streaming accumulation buffer */
        if (bridge.accumulated) {
            bridge.accumulated[0] = '\0';
            bridge.accumulated_len = 0;
        }
        if (bridge.thinking_accumulated) {
            bridge.thinking_accumulated[0] = '\0';
            bridge.thinking_accumulated_len = 0;
        }

        /* B. Build the LLM call request (Responses API in-turn incremental continuation) */
        bool use_delta = (env.is_responses_driver && !ctx->disable_responses_chaining &&
                          env.active_response_id[0] && env.chained_msg_idx > 0 &&
                          env.chained_msg_idx < env.mc);
        csilk_ai_chat_request_t req = {
            .model = env.model,
            .messages = use_delta ? (env.msgs + env.chained_msg_idx) : env.msgs,
            .message_count = use_delta ? (env.mc - env.chained_msg_idx) : env.mc,
            .temperature = ctx->temperature,
            .top_p = ctx->top_p,
            .max_tokens = loop_effective_max_tokens(env.is_openai_driver, ctx->max_tokens),
            .stream = (!ctx->disable_stream && cbs && cbs->on_text_chunk) ? 1 : 0,
            .on_chunk = loop_stream_on_text_chunk,
            .on_reasoning_chunk = loop_stream_on_thinking_chunk,
            .user_data = &bridge,
            .tools = (csilk_ai_tool_t*)env.tools,
            .tool_count = env.tool_count,
            .tool_choice = "auto",
            .reasoning_effort = ctx->reasoning_effort[0] ? ctx->reasoning_effort : NULL,
            .has_enable_thinking = ctx->has_enable_thinking,
            .enable_thinking = ctx->enable_thinking,
            .timeout_ms = env.http_timeout_ms,
        };
        ai_cmodel_chat_ext_t ext = {
            .prompt_cache_key = env.prompt_cache_key[0] ? env.prompt_cache_key : NULL,
            .previous_response_id = use_delta ? env.active_response_id : NULL,
            .service_tier = ctx->service_tier[0] ? ctx->service_tier : NULL,
            .text_verbosity = ctx->model_verbosity[0] ? ctx->model_verbosity : NULL,
            .reasoning_summary = ctx->reasoning_summary[0] ? ctx->reasoning_summary : NULL,
            .enable_prompt_cache = (!ctx->disable_prompt_cache),
            .responses_store = (env.is_responses_driver && !ctx->disable_responses_chaining),
        };

        csilk_ai_chat_response_t ai_res = {0};
        int                      rc = loop_chat_with_retry(env.ai_inst,
                                                           &req,
                                                           &ai_res,
                                                           &ext,
                                                           ctx,
                                                           &env,
                                                           &bridge,
                                                           cbs,
                                                           user_data,
                                                           &env.msgs,
                                                           &env.mc,
                                                           true,
                                                           loop_effective_max_retries(ctx));

        if (rc == 0 && env.is_responses_driver && !ctx->disable_responses_chaining &&
            ext.response_id[0]) {
            snprintf(env.active_response_id, sizeof(env.active_response_id), "%s", ext.response_id);
            snprintf(ctx->stats.last_response_id,
                     sizeof(ctx->stats.last_response_id),
                     "%s",
                     ext.response_id);
            env.chained_msg_idx = env.mc;
        } else if (rc != 0) {
            env.active_response_id[0] = '\0';
            env.chained_msg_idx = 0;
        }

        /* Record exact or estimation-fallback token usage and cost with cache discount */
        int est_prompt = ai_res.prompt_tokens;
        int est_cached = ext.cached_tokens;
        int est_completion = ai_res.completion_tokens;
        int est_reasoning = ext.reasoning_tokens;
        if (rc == 0 && !ext.usage_available && est_prompt == 0 && est_completion == 0) {
            ctx->stats.estimated_fallback_calls++;
            est_prompt = (int)coding_compact_estimate_ai_messages_tokens(env.msgs, env.mc);
            if (bridge.accumulated_len > 0 || bridge.thinking_accumulated_len > 0) {
                est_completion =
                    (int)((bridge.accumulated_len + bridge.thinking_accumulated_len) / 2 + 1);
            }
        } else if (req.stream && est_completion == 0 &&
                   (bridge.accumulated_len > 0 || bridge.thinking_accumulated_len > 0)) {
            est_completion = (int)((bridge.accumulated_len + bridge.thinking_accumulated_len) / 2 + 1);
        }
        double step_cost = 0.0;
        mf_ai_rule_calculate_token_cost_ex(est_prompt,
                                           est_cached,
                                           est_completion,
                                           env.eff_price_in,
                                           env.eff_price_cached_in,
                                           env.eff_price_out,
                                           &step_cost);
        ai_runtime_limits_record_tokens_ex(
            &ctx->stats, est_prompt, est_cached, est_completion, est_reasoning, step_cost);

        /* Client disconnect or user cancellation -> cooperative cancellation */
        if (loop_is_cancelled(ctx->cancel_token)) {
            ai_runtime_status_set(&status,
                                  AI_RUNTIME_ERR_CANCELLED,
                                  "Execution cancelled",
                                  "Cancellation requested");
            csilk_ai_chat_response_free(&ai_res);
            break;
        }

        if (rc != 0) {
            const char* emsg = (ai_res.error_message && ai_res.error_message[0])
                                   ? ai_res.error_message
                                   : "AI model invocation error";
            int         timed_out = loop_is_timeout_error_msg(emsg);
            ai_runtime_status_set(&status,
                                  timed_out ? AI_RUNTIME_ERR_TIMEOUT : AI_RUNTIME_ERR_MODEL,
                                  timed_out ? "AI model request timed out"
                                            : "AI model request failed",
                                  emsg);
            model_call_failed = 1;
            csilk_ai_chat_response_free(&ai_res);
            break;
        }

        /* Trigger async summary */
        ai_summary_maybe_trigger(pool, ctx);

        /* C. Model outputs final text (no subsequent tool calls) */
        if (ai_res.tool_call_count == 0) {
            const char* final_text = (ai_res.content && ai_res.content[0])
                                         ? ai_res.content
                                         : (bridge.accumulated ? bridge.accumulated : "");
            const char* final_thinking =
                (bridge.thinking_accumulated && bridge.thinking_accumulated[0])
                    ? bridge.thinking_accumulated
                    : (ai_res.reasoning_content ? ai_res.reasoning_content : NULL);
            if ((!final_text || !final_text[0]) && ctx->stats.iterations_done > 0 &&
                empty_recoveries < 1 && ctx->stats.iterations_done + 1 < max_turns &&
                !(ctx->cancel_token && *(ctx->cancel_token))) {
                empty_recoveries++;
                (void)loop_append_user_notice(
                    &env.msgs,
                    &env.mc,
                    "The previous turn returned an empty response after tool execution. "
                    "Please provide a concise final answer based on the tool outputs above.");
                csilk_ai_chat_response_free(&ai_res);
                ctx->stats.iterations_done++;
                continue;
            }
            if (!req.stream && cbs) {
                if (final_thinking && final_thinking[0] && cbs->on_thinking_chunk) {
                    cbs->on_thinking_chunk(final_thinking, user_data);
                }
                if (final_text && final_text[0] && cbs->on_text_chunk) {
                    cbs->on_text_chunk(final_text, user_data);
                }
            }
            const char* mem_refs_s =
                ctx->metadata ? csilk_json_get_string(ctx->metadata, "_memory_refs_json") : NULL;
            loop_persist_assistant_message(pool,
                                           ctx->session_id,
                                           env.model,
                                           final_text,
                                           final_thinking,
                                           tc_record,
                                           mem_refs_s,
                                           cbs,
                                           user_data);
            if (pool && ctx->user_id > 0 && ctx->session_id > 0) {
                ai_memory_distill_maybe_trigger(pool, ctx->user_id, ctx->session_id);
                ai_summary_maybe_trigger_topic(pool, ctx);
            }
            ai_runtime_status_set(&status, AI_RUNTIME_ERR_OK, "OK", NULL);
            csilk_ai_chat_response_free(&ai_res);
            got_text = 1;
            break;
        }

        /* D. Process tool calls (Function Calling) */
        if (!ai_runtime_limits_check_tool_budget(
                &ctx->limits, &ctx->stats, (int)ai_res.tool_call_count, &status)) {
            csilk_ai_chat_response_free(&ai_res);
            break;
        }

        /* Append assistant message (including tool_calls) */
        size_t       n_calls = ai_res.tool_call_count;
        const size_t asst_idx = loop_append_assistant_tool_message(
            &env.msgs, &env.mc, ai_res.content, ai_res.tool_calls, n_calls);
        if (asst_idx == (size_t)-1) {
            ai_runtime_status_set(
                &status, AI_RUNTIME_ERR_TOOL, "Out of memory appending tool message", NULL);
            csilk_ai_chat_response_free(&ai_res);
            break;
        }

        size_t mc_before_dispatch = env.mc;
        loop_dispatch_mixed_tools(pool,
                                  ctx,
                                  env.msgs[asst_idx].tool_calls,
                                  n_calls,
                                  env.trace,
                                  cbs,
                                  user_data,
                                  tc_record,
                                  seen_hashes,
                                  &seen_count,
                                  &env.msgs,
                                  &env.mc);

        size_t appended_tool_msgs = (env.mc > mc_before_dispatch) ? (env.mc - mc_before_dispatch) : 0;
        if (appended_tool_msgs > 0 && !(ctx->cancel_token && *(ctx->cancel_token))) {
            size_t err_cnt = 0;
            bool   saw_patch_ok = false;
            bool   saw_env_blocker = false;
            for (size_t k = mc_before_dispatch; k < env.mc; k++) {
                if (loop_tool_result_is_error(env.msgs[k].content)) {
                    err_cnt++;
                }
                if (loop_tool_result_is_env_blocker(env.msgs[k].content)) {
                    saw_env_blocker = true;
                }
            }
            for (size_t ci = 0; ci < n_calls; ci++) {
                if (env.msgs[asst_idx].tool_calls[ci].name &&
                    strcmp(env.msgs[asst_idx].tool_calls[ci].name, "apply_patch") == 0 &&
                    err_cnt == 0) {
                    saw_patch_ok = true;
                }
            }
            if (saw_patch_ok) {
                env_blocker_hits = 0;
            } else if (saw_env_blocker) {
                env_blocker_hits++;
            }
            if (env_blocker_hits >= 3 && env_nudges < 2) {
                env_nudges++;
                env_blocker_hits = 0;
                (void)loop_append_user_notice(
                    &env.msgs,
                    &env.mc,
                    "[Runtime notice] Repeated commands hit offline/read-only sandbox constraints "
                    "(network disabled, $HOME/system paths read-only, or pip unavailable). "
                    "Do NOT retry pip/npm/apt/pacman installs or curl/wget/network commands; "
                    "proceed directly with minimal source edits and local/stdlib verification.");
            }
            if (err_cnt == appended_tool_msgs) {
                consecutive_all_err_turns++;
                uint64_t sig = loop_turn_calls_signature(env.msgs[asst_idx].tool_calls, n_calls);
                if (sig == last_err_sig) {
                    consecutive_same_err++;
                } else {
                    last_err_sig = sig;
                    consecutive_same_err = 1;
                }
            } else {
                consecutive_all_err_turns = 0;
                consecutive_same_err = 0;
                last_err_sig = 0;
            }
            if ((consecutive_same_err >= 3 || consecutive_all_err_turns >= 5) && doom_nudges < 2) {
                doom_nudges++;
                consecutive_same_err = 0;
                consecutive_all_err_turns = 0;
                seen_count = 0;
                (void)loop_append_user_notice(
                    &env.msgs,
                    &env.mc,
                    "[Runtime notice] Multiple consecutive tool calls failed without progress. "
                    "Stop repeating the same failing call, inspect the exact error reason, "
                    "try a different approach, or explain the blocker concisely to the user.");
            }
        }

        csilk_ai_chat_response_free(&ai_res);
        if (cbs && cbs->on_steer_poll && !(ctx->cancel_token && *(ctx->cancel_token))) {
            char steer_buf[4096] = {0};
            if (cbs->on_steer_poll(steer_buf, sizeof(steer_buf), user_data) && steer_buf[0]) {
                if (loop_append_user_notice(&env.msgs, &env.mc, steer_buf)) {
                    seen_count = 0;
                }
            }
        }
        ctx->stats.iterations_done++;
        if (ctx->enable_coding_tools && !budget_warned && max_turns >= 6 &&
            !(ctx->cancel_token && *(ctx->cancel_token))) {
            int rem = max_turns - ctx->stats.iterations_done;
            int warn_rem = max_turns / 6;
            if (warn_rem < 3) warn_rem = 3;
            if (warn_rem > 6) warn_rem = 6;
            if (rem == warn_rem) {
                budget_warned = true;
                char bnotice[320];
                snprintf(bnotice,
                         sizeof(bnotice),
                         "[Runtime notice] Only %d turns remaining before the execution budget ends (%d/%d). "
                         "Stop exploratory or environment-setup loops immediately: apply your minimal code fix "
                         "now if not yet written, run a fast verification check, and provide your concise final response.",
                         rem,
                         ctx->stats.iterations_done,
                         max_turns);
                (void)loop_append_user_notice(&env.msgs, &env.mc, bnotice);
            }
        }
    }

    if (!got_text && status.code == AI_RUNTIME_ERR_OK) {
        char max_detail[256];
        snprintf(max_detail,
                 sizeof(max_detail),
                 "Max turns reached (%d/%d) — reply 'continue' or raise max_turns (--max-turns N / pico-agent config set max_turns N)",
                 ctx->stats.iterations_done,
                 max_turns);
        ai_runtime_status_set(&status,
                              AI_RUNTIME_ERR_TIMEOUT,
                              "Execution finished without final text response",
                              max_detail);
    }

    /* Budget/turn limit exhausted -> append one tool-free convergence call */
    if (!got_text && !model_call_failed &&
        (status.code == AI_RUNTIME_ERR_TIMEOUT || status.code == AI_RUNTIME_ERR_TOOL ||
         status.code == AI_RUNTIME_ERR_CONTEXT_OVERFLOW) &&
        !(ctx->cancel_token && *(ctx->cancel_token))) {
        if (loop_execute_budget_wrap(pool,
                                     ctx,
                                     &env,
                                     env.ai_inst,
                                     env.model,
                                     env.is_openai_driver,
                                     &env.msgs,
                                     &env.mc,
                                     env.http_timeout_ms,
                                     env.eff_price_in,
                                     env.eff_price_out,
                                     status.detail[0] ? status.detail : status.message,
                                     &bridge,
                                     tc_record,
                                     cbs,
                                     user_data,
                                     &status)) {
            got_text = 1;
        }
    }

    /* Persist partial assistant text and reasoning from interrupted/timed-out turns */
    if (!got_text && pool && ctx->session_id > 0 &&
        ((bridge.accumulated && bridge.accumulated[0]) ||
         (bridge.thinking_accumulated && bridge.thinking_accumulated[0])) &&
        (status.code != AI_RUNTIME_ERR_MODEL || (bridge.accumulated && bridge.accumulated[0]))) {
        const char* final_text =
            (bridge.accumulated && bridge.accumulated[0]) ? bridge.accumulated : "[Thinking interrupted]";
        const char* mem_refs_s =
            ctx->metadata ? csilk_json_get_string(ctx->metadata, "_memory_refs_json") : NULL;
        loop_persist_assistant_message(pool,
                                       ctx->session_id,
                                       env.model,
                                       final_text,
                                       bridge.thinking_accumulated,
                                       tc_record,
                                       mem_refs_s,
                                       cbs,
                                       user_data);
        got_text = 1;
    }

    /* Trace settlement */
    loop_finalize_trace(env.trace,
                        env.auto_created_trace,
                        pool,
                        env.eff_price_in,
                        env.eff_price_out,
                        ctx->stats.prompt_tokens,
                        ctx->stats.completion_tokens,
                        &ctx->stats,
                        &status);

    /* Terminal notification */
    loop_notify_final_status(&status, &ctx->stats, cbs, user_data);

    /* Resource cleanup */
    if (bridge.accumulated) {
        free(bridge.accumulated);
    }
    if (bridge.thinking_accumulated) {
        free(bridge.thinking_accumulated);
    }
    csilk_json_free(tc_record);
    if (env.had_full_compact && env.msgs && env.mc > 0) {
        csilk_json_t* exported = coding_compact_export_history_from_ai_messages(
            env.msgs,
            env.mc,
            env.last_compact_trigger,
            env.last_compact_strategy,
            env.last_compact_messages,
            env.last_compact_tokens_before,
            env.last_compact_tokens_after,
            NULL);
        if (exported) {
            csilk_json_free(ctx->compacted_history);
            ctx->compacted_history = exported;
        }
    }
    loop_cleanup_env(&env);

    return status;
}

/* -------------------------------------------------------------------------- */
/* Synchronous execution entry                                                                 */
/* -------------------------------------------------------------------------- */


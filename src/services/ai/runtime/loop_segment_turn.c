/**
 * @file loop_segment_turn.c
 * @brief Single-segment agent loop execution.
 */
#include "services/ai/runtime/loop_segment_internal.h"
#include "services/ai/runtime/loop_timeout_policy.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_execution_policy.h"
#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/summary.h"
#include "domain/ai/rules.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
reset_seg_bridge(loop_stream_bridge_t* b)
{
    if (b->accumulated) {
        b->accumulated[0] = '\0';
        b->accumulated_len = 0;
    }
    if (b->thinking_accumulated) {
        b->thinking_accumulated[0] = '\0';
        b->thinking_accumulated_len = 0;
    }
}

static int
clamp_req_timeout_ms(const ai_runtime_context_t* ctx, const loop_exec_env_t* env, int64_t elapsed_ms)
{
    /* Unified stream-timeout policy (JeikCode timeouts.rs port): the request
     * bound is the minimum of the adapter transport timeout, the tightest
     * armed content-phase limit (ttft/streaming), and the remaining global
     * execution budget. Content clocks bound the stream; the adapter enforces
     * the resolved value via timeout_ms. */
    loop_timeout_policy_t policy = loop_timeout_policy_production();
    int64_t rem = 0;
    if (ctx->limits.timeout_ms > 0) {
        rem = ctx->limits.timeout_ms - elapsed_ms;
        if (rem < 1) {
            rem = 1;
        }
    }
    int64_t resolved =
        loop_timeout_resolve_request_ms(&policy, env->http_timeout_ms, rem);
    int timeout_ms = (resolved > 0 && resolved < (int64_t)INT32_MAX) ? (int)resolved
                                                                     : env->http_timeout_ms;
    return timeout_ms;
}

loop_segment_result_t
loop_run_segment(csilk_db_pool_t*              pool,
                 ai_runtime_context_t*         ctx,
                 loop_exec_env_t*              env,
                 const ai_runtime_callbacks_t* cbs,
                 void*                         user_data,
                 loop_stream_bridge_t*         bridge,
                 csilk_json_t*                 tc_record,
                 loop_segment_state_t*         seg,
                 int                           segment_start_iterations,
                 int                           segment_cap,
                 const struct timespec*        start_ts,
                 ai_runtime_status_t*          out_status)
{
    loop_segment_result_t res = {.outcome = LOOP_SEG_SEGMENT_LIMIT};

    while (ctx->stats.iterations_done - segment_start_iterations < segment_cap) {
        if (!ctx->execution_policy_explicit) {
            ctx->turn_execution_policy =
                coding_exec_policy_from_ai_messages(env->msgs, env->mc);
        }
        int     local = ctx->stats.iterations_done - segment_start_iterations;
        int64_t elapsed_ms = loop_segment_elapsed_ms(start_ts);
        ctx->stats.elapsed_ms = elapsed_ms;

        ai_runtime_limit_stop_t stop = AI_RUNTIME_LIMIT_STOP_NONE;
        if (!ai_runtime_limits_check_pre_turn_ex(
                &ctx->limits, &ctx->stats, local, ctx->cancel_token, elapsed_ms, out_status, &stop)) {
            res.stop = stop;
            res.outcome = (stop == AI_RUNTIME_LIMIT_STOP_CANCELLED) ? LOOP_SEG_CANCELLED
                        : (stop == AI_RUNTIME_LIMIT_STOP_MAX_ITERATIONS) ? LOOP_SEG_SEGMENT_LIMIT
                        : LOOP_SEG_BUDGET;
            res.local_iterations = local;
            return res;
        }
        if (ctx->enable_coding_tools) {
            loop_segment_maybe_compact_mid_turn(ctx, env, seg, cbs, user_data);
        }
        reset_seg_bridge(bridge);

        bool use_delta = (env->is_responses_driver && !ctx->disable_responses_chaining &&
                          env->active_response_id[0] && env->chained_msg_idx > 0 &&
                          env->chained_msg_idx < env->mc);
        csilk_ai_chat_request_t req = {
            .model = env->model,
            .messages = use_delta ? (env->msgs + env->chained_msg_idx) : env->msgs,
            .message_count = use_delta ? (env->mc - env->chained_msg_idx) : env->mc,
            .temperature = ctx->temperature,
            .top_p = ctx->top_p,
            .max_tokens = loop_effective_max_tokens(env->is_openai_driver, ctx->max_tokens),
            .stream = (!ctx->disable_stream && cbs && cbs->on_text_chunk) ? 1 : 0,
            .on_chunk = loop_stream_on_text_chunk,
            .on_reasoning_chunk = loop_stream_on_thinking_chunk,
            .user_data = bridge,
            .tools = (csilk_ai_tool_t*)env->tools,
            .tool_count = env->tool_count,
            .tool_choice = "auto",
            .reasoning_effort = ctx->reasoning_effort[0] ? ctx->reasoning_effort : NULL,
            .has_enable_thinking = ctx->has_enable_thinking,
            .enable_thinking = ctx->enable_thinking,
            .timeout_ms = clamp_req_timeout_ms(ctx, env, elapsed_ms),
        };
        ai_cmodel_chat_ext_t ext = {
            .prompt_cache_key = env->prompt_cache_key[0] ? env->prompt_cache_key : NULL,
            .previous_response_id = use_delta ? env->active_response_id : NULL,
            .service_tier = ctx->service_tier[0] ? ctx->service_tier : NULL,
            .text_verbosity = ctx->model_verbosity[0] ? ctx->model_verbosity : NULL,
            .reasoning_summary = ctx->reasoning_summary[0] ? ctx->reasoning_summary : NULL,
            .enable_prompt_cache = (!ctx->disable_prompt_cache),
            .responses_store = (env->is_responses_driver && !ctx->disable_responses_chaining),
        };
        csilk_ai_chat_response_t ai_res = {0};
        int rc = loop_chat_with_retry(env->ai_inst, &req, &ai_res, &ext, ctx, env, bridge,
                                      cbs, user_data, &env->msgs, &env->mc, true,
                                      loop_effective_max_retries(ctx));
        if (rc == 0 && env->is_responses_driver && !ctx->disable_responses_chaining && ext.response_id[0]) {
            snprintf(env->active_response_id, sizeof(env->active_response_id), "%s", ext.response_id);
            snprintf(ctx->stats.last_response_id, sizeof(ctx->stats.last_response_id), "%s", ext.response_id);
            env->chained_msg_idx = env->mc;
        } else if (rc != 0) {
            env->active_response_id[0] = '\0';
            env->chained_msg_idx = 0;
        }

        int est_prompt = ai_res.prompt_tokens;
        int est_cached = ext.cached_tokens;
        int est_completion = ai_res.completion_tokens;
        int est_reasoning = ext.reasoning_tokens;
        if (rc == 0 && !ext.usage_available && est_prompt == 0 && est_completion == 0) {
            ctx->stats.estimated_fallback_calls++;
            est_prompt = (int)coding_compact_estimate_ai_messages_tokens(env->msgs, env->mc);
            if (bridge->accumulated_len > 0 || bridge->thinking_accumulated_len > 0) {
                est_completion = (int)((bridge->accumulated_len + bridge->thinking_accumulated_len) / 2 + 1);
            }
        } else if (req.stream && est_completion == 0 &&
                   (bridge->accumulated_len > 0 || bridge->thinking_accumulated_len > 0)) {
            est_completion = (int)((bridge->accumulated_len + bridge->thinking_accumulated_len) / 2 + 1);
        }
        double step_cost = 0.0;
        mf_ai_rule_calculate_token_cost_ex(est_prompt, est_cached, est_completion,
                                           env->eff_price_in, env->eff_price_cached_in,
                                           env->eff_price_out, &step_cost);
        ai_runtime_limits_record_tokens_ex(&ctx->stats, est_prompt, est_cached, est_completion,
                                           est_reasoning, step_cost);

        if (loop_is_cancelled(ctx->cancel_token)) {
            ai_runtime_status_set(out_status, AI_RUNTIME_ERR_CANCELLED, "Execution cancelled", "Cancellation requested");
            csilk_ai_chat_response_free(&ai_res);
            res.outcome = LOOP_SEG_CANCELLED;
            res.stop = AI_RUNTIME_LIMIT_STOP_CANCELLED;
            res.local_iterations = ctx->stats.iterations_done - segment_start_iterations;
            return res;
        }
        if (rc != 0) {
            const char* emsg = (ai_res.error_message && ai_res.error_message[0])
                                   ? ai_res.error_message : "AI model invocation error";
            int timed_out = loop_is_timeout_error_msg(emsg);
            ai_runtime_status_set(out_status, timed_out ? AI_RUNTIME_ERR_TIMEOUT : AI_RUNTIME_ERR_MODEL,
                                  timed_out ? "AI model request timed out" : "AI model request failed", emsg);
            csilk_ai_chat_response_free(&ai_res);
            res.outcome = LOOP_SEG_MODEL_ERROR;
            res.model_call_failed = true;
            res.local_iterations = ctx->stats.iterations_done - segment_start_iterations;
            return res;
        }

        ai_summary_maybe_trigger(pool, ctx);

        if (ai_res.tool_call_count == 0) {
            const char* final_text = (ai_res.content && ai_res.content[0])
                                         ? ai_res.content : (bridge->accumulated ? bridge->accumulated : "");
            const char* final_thinking = (bridge->thinking_accumulated && bridge->thinking_accumulated[0])
                                             ? bridge->thinking_accumulated
                                             : (ai_res.reasoning_content ? ai_res.reasoning_content : NULL);
            if ((!final_text || !final_text[0]) && local > 0 && seg->empty_recoveries < 1 &&
                local + 1 < segment_cap && !loop_is_cancelled(ctx->cancel_token)) {
                seg->empty_recoveries++;
                (void)loop_append_user_notice(
                    &env->msgs, &env->mc,
                    "Empty response after tool calls; give a concise final answer from the outputs above.");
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
            const char* mem_refs_s = ctx->metadata ? csilk_json_get_string(ctx->metadata, "_memory_refs_json") : NULL;
            loop_persist_assistant_message(pool, ctx->session_id, env->model, final_text,
                                           final_thinking, tc_record, mem_refs_s, cbs, user_data);
            if (pool && ctx->user_id > 0 && ctx->session_id > 0) {
                ai_memory_distill_maybe_trigger(pool, ctx->user_id, ctx->session_id);
                ai_summary_maybe_trigger_topic(pool, ctx);
            }
            ai_runtime_status_set(out_status, AI_RUNTIME_ERR_OK, "OK", NULL);
            csilk_ai_chat_response_free(&ai_res);
            res.outcome = LOOP_SEG_FINAL_TEXT;
            res.local_iterations = ctx->stats.iterations_done - segment_start_iterations;
            return res;
        }

        if (!ai_runtime_limits_check_tool_budget(&ctx->limits, &ctx->stats, (int)ai_res.tool_call_count, out_status)) {
            csilk_ai_chat_response_free(&ai_res);
            res.outcome = LOOP_SEG_BUDGET;
            res.stop = AI_RUNTIME_LIMIT_STOP_TOOL_BUDGET;
            res.local_iterations = ctx->stats.iterations_done - segment_start_iterations;
            return res;
        }

        size_t n_calls = ai_res.tool_call_count;
        const size_t asst_idx = loop_append_assistant_tool_message(
            &env->msgs, &env->mc, ai_res.content, ai_res.tool_calls, n_calls);
        if (asst_idx == (size_t)-1) {
            ai_runtime_status_set(out_status, AI_RUNTIME_ERR_TOOL, "Out of memory appending tool message", NULL);
            csilk_ai_chat_response_free(&ai_res);
            res.outcome = LOOP_SEG_ERROR;
            res.local_iterations = ctx->stats.iterations_done - segment_start_iterations;
            return res;
        }
        size_t mc_before = env->mc;
        loop_dispatch_mixed_tools(pool, ctx, env->msgs[asst_idx].tool_calls, n_calls, env->trace,
                                  cbs, user_data, tc_record, seg->seen_hashes, &seg->seen_count,
                                  &env->msgs, &env->mc);
        loop_segment_handle_post_tool_nudges(ctx, env, seg, asst_idx, n_calls, mc_before);
        csilk_ai_chat_response_free(&ai_res);
        if (cbs && cbs->on_steer_poll && !loop_is_cancelled(ctx->cancel_token)) {
            char steer_buf[4096] = {0};
            if (cbs->on_steer_poll(steer_buf, sizeof(steer_buf), user_data) && steer_buf[0]) {
                /* Steer messages are real user input: never wrap them as a
                 * runtime notice (the model must read them as user words). */
                if (loop_append_user_message(&env->msgs, &env->mc, steer_buf, false)) {
                    seg->seen_count = 0;
                }
            }
        }
        ctx->stats.iterations_done++;
        int next_local = ctx->stats.iterations_done - segment_start_iterations;
        if (ctx->enable_coding_tools && !loop_is_cancelled(ctx->cancel_token) &&
            segment_cap >= 6) {
            char bnotice[384];
            loop_budget_notice_kind_t kind =
                loop_budget_plan_notice(segment_cap, next_local, seg, bnotice, sizeof(bnotice));
            if (kind != LOOP_BUDGET_NOTICE_NONE) {
                (void)loop_append_user_notice(&env->msgs, &env->mc, bnotice);
            }
        }
    }

    ctx->stats.elapsed_ms = loop_segment_elapsed_ms(start_ts);
    res.local_iterations = ctx->stats.iterations_done - segment_start_iterations;
    if (loop_is_cancelled(ctx->cancel_token)) {
        ai_runtime_status_set(out_status, AI_RUNTIME_ERR_CANCELLED, "Execution cancelled", "Cancellation requested");
        res.outcome = LOOP_SEG_CANCELLED;
        res.stop = AI_RUNTIME_LIMIT_STOP_CANCELLED;
        return res;
    }
    res.outcome = LOOP_SEG_SEGMENT_LIMIT;
    res.stop = AI_RUNTIME_LIMIT_STOP_MAX_ITERATIONS;
    return res;
}

/* -------------------------------------------------------------------------- */
/* Budget pressure notices (JeikCode RoundBudgetHook port)                    */
/* -------------------------------------------------------------------------- */

loop_budget_notice_kind_t
loop_budget_plan_notice(int                    segment_cap,
                        int                    next_local,
                        loop_segment_state_t*  seg,
                        char*                  out,
                        size_t                 cap)
{
    if (!seg || !out || cap == 0 || segment_cap < 6 || next_local <= 0 ||
        next_local >= segment_cap) {
        return LOOP_BUDGET_NOTICE_NONE;
    }
    int rem = segment_cap - next_local;

    /* One-shot "N turns left" notice near cap/6 (pre-existing behaviour). */
    int warn_rem = segment_cap / 6;
    if (warn_rem < 3) warn_rem = 3;
    if (warn_rem > 6) warn_rem = 6;
    if (!seg->budget_warned && rem == warn_rem) {
        seg->budget_warned = true;
        snprintf(out, cap,
                 "[Runtime notice] %d turns left (%d/%d). Stop exploring: apply minimal fix, "
                 "run a fast check, and reply concisely.",
                 rem, next_local, segment_cap);
        return LOOP_BUDGET_NOTICE_ONE_SHOT;
    }

    /* Escalating pressure inside the 70% zone: soft reminder every turn
     * (bounded), hard FINAL notice on the last executing turn. */
    int pressure_from = segment_cap * 7 / 10;
    if (next_local >= pressure_from) {
        if (next_local == segment_cap - 1) {
            seg->budget_final_fired = true;
            snprintf(out, cap,
                     "[Runtime notice] FINAL turn (%d/%d). This is your last turn before "
                     "the budget cutoff: finish the current fix, run one fast check, and "
                     "reply with your final summary NOW. Do not start new exploration.",
                     next_local, segment_cap);
            return LOOP_BUDGET_NOTICE_FINAL;
        }
        if (seg->budget_soft_fired < 3) {
            seg->budget_soft_fired++;
            snprintf(out, cap,
                     "[Runtime notice] Budget pressure: %d/%d turns used, %d left. Stop "
                     "broad exploration; commit the work you are already confident about "
                     "and only open new files to confirm a specific suspicion.",
                     next_local, segment_cap, rem);
            return LOOP_BUDGET_NOTICE_SOFT;
        }
    }
    return LOOP_BUDGET_NOTICE_NONE;
}

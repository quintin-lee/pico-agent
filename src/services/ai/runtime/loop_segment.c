/**
 * @file loop_segment.c
 * @brief Segmented auto-continuation orchestration and hidden checkpoint injection.
 */
#include "services/ai/runtime/loop_segment_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* k_ckpt_prompt =
    "[System checkpoint] Summarize the current task state so the next segment can continue "
    "seamlessly: (1) completed work, (2) remaining work, (3) next concrete steps. "
    "Be concise. Do not call any tools.";

static const char* k_continuation_notice =
    "[System continuation] Continue the original user task from the checkpoint summary above. "
    "Do not repeat completed work. Use tools as needed, and produce the final answer when the "
    "task is complete.";

void
loop_segment_state_init(loop_segment_state_t* seg)
{
    if (seg) {
        memset(seg, 0, sizeof(*seg));
    }
}

ai_runtime_limit_stop_t
loop_segment_classify_budget(const ai_runtime_limits_t* limits,
                             const ai_runtime_stats_t*  stats,
                             int64_t                    elapsed_ms)
{
    if (!limits || !stats) {
        return AI_RUNTIME_LIMIT_STOP_NONE;
    }
    if (limits->timeout_ms > 0 && elapsed_ms >= limits->timeout_ms) {
        return AI_RUNTIME_LIMIT_STOP_TIMEOUT;
    }
    if (limits->token_budget > 0 && stats->total_tokens >= limits->token_budget) {
        return AI_RUNTIME_LIMIT_STOP_TOKEN_BUDGET;
    }
    if (limits->cost_budget > 0.0 && stats->total_cost >= limits->cost_budget) {
        return AI_RUNTIME_LIMIT_STOP_COST_BUDGET;
    }
    if (limits->tool_budget > 0 && stats->tool_calls_count >= limits->tool_budget) {
        return AI_RUNTIME_LIMIT_STOP_TOOL_BUDGET;
    }
    return AI_RUNTIME_LIMIT_STOP_NONE;
}

static const char*
stop_to_budget_reason(ai_runtime_limit_stop_t stop)
{
    switch (stop) {
    case AI_RUNTIME_LIMIT_STOP_TIMEOUT:
        return "timeout";
    case AI_RUNTIME_LIMIT_STOP_TOKEN_BUDGET:
        return "token_budget";
    case AI_RUNTIME_LIMIT_STOP_COST_BUDGET:
        return "cost_budget";
    case AI_RUNTIME_LIMIT_STOP_TOOL_BUDGET:
        return "tool_budget";
    case AI_RUNTIME_LIMIT_STOP_MAX_ITERATIONS:
        return "max_turns";
    default:
        return "";
    }
}

static void
set_budget_stop_status(const ai_runtime_limits_t* limits,
                       const ai_runtime_stats_t*  stats,
                       ai_runtime_limit_stop_t    stop,
                       int64_t                    elapsed_ms,
                       ai_runtime_status_t*       out_status)
{
    char detail[160];
    switch (stop) {
    case AI_RUNTIME_LIMIT_STOP_TIMEOUT:
        snprintf(detail,
                 sizeof(detail),
                 "Elapsed %lld ms exceeded timeout %lld ms",
                 (long long)elapsed_ms,
                 (long long)limits->timeout_ms);
        ai_runtime_status_set(out_status, AI_RUNTIME_ERR_TIMEOUT, "Execution timeout", detail);
        break;
    case AI_RUNTIME_LIMIT_STOP_TOKEN_BUDGET:
        snprintf(detail,
                 sizeof(detail),
                 "Total tokens %d exceeded budget %d",
                 stats->total_tokens,
                 limits->token_budget);
        ai_runtime_status_set(
            out_status, AI_RUNTIME_ERR_CONTEXT_OVERFLOW, "Token budget exceeded", detail);
        break;
    case AI_RUNTIME_LIMIT_STOP_COST_BUDGET:
        snprintf(detail,
                 sizeof(detail),
                 "Total cost $%.4f exceeded budget $%.4f",
                 stats->total_cost,
                 limits->cost_budget);
        ai_runtime_status_set(
            out_status, AI_RUNTIME_ERR_CONTEXT_OVERFLOW, "Cost budget exceeded", detail);
        break;
    case AI_RUNTIME_LIMIT_STOP_TOOL_BUDGET:
        snprintf(detail,
                 sizeof(detail),
                 "Tool budget exhausted (%d/%d)",
                 stats->tool_calls_count,
                 limits->tool_budget);
        ai_runtime_status_set(out_status, AI_RUNTIME_ERR_TOOL, "Tool budget exceeded", detail);
        break;
    default:
        break;
    }
}

static bool
append_assistant_summary(csilk_ai_message_t** msgs_ptr, size_t* mc_ptr, char* owned_text)
{
    if (!msgs_ptr || !mc_ptr || !owned_text || !owned_text[0]) {
        free(owned_text);
        return false;
    }
    csilk_ai_message_t* grown =
        (csilk_ai_message_t*)realloc(*msgs_ptr, sizeof(csilk_ai_message_t) * (*mc_ptr + 1));
    if (!grown) {
        free(owned_text);
        return false;
    }
    *msgs_ptr = grown;
    (*msgs_ptr)[(*mc_ptr)++] = (csilk_ai_message_t){
        .role = "assistant",
        .content = owned_text,
        .tool_call_id = NULL,
        .tool_calls = NULL,
        .tool_call_count = 0,
    };
    return true;
}

static bool
run_visible_wrap(csilk_db_pool_t*              pool,
                 ai_runtime_context_t*         ctx,
                 loop_exec_env_t*              env,
                 loop_stream_bridge_t*         bridge,
                 csilk_json_t*                 tc_record,
                 const ai_runtime_callbacks_t* cbs,
                 void*                         user_data,
                 ai_runtime_status_t*          status)
{
    if (loop_is_cancelled(ctx->cancel_token)) {
        return false;
    }
    return loop_execute_budget_wrap(pool,
                                    ctx,
                                    env,
                                    env->ai_inst,
                                    env->model,
                                    env->is_openai_driver,
                                    &env->msgs,
                                    &env->mc,
                                    env->http_timeout_ms,
                                    env->eff_price_in,
                                    env->eff_price_out,
                                    status->detail[0] ? status->detail : status->message,
                                    bridge,
                                    tc_record,
                                    cbs,
                                    user_data,
                                    status);
}

ai_runtime_status_t
loop_run_segments(csilk_db_pool_t*              pool,
                  ai_runtime_context_t*         ctx,
                  loop_exec_env_t*              env,
                  const ai_runtime_callbacks_t* cbs,
                  void*                         user_data,
                  loop_stream_bridge_t*         bridge,
                  csilk_json_t*                 tc_record,
                  const struct timespec*        start_ts,
                  bool*                         out_text_produced,
                  ai_runtime_status_t*          out_status)
{
    ai_runtime_status_t status = {0};
    ai_runtime_status_set(&status, AI_RUNTIME_ERR_OK, "OK", NULL);

    int segment_cap = (ctx->limits.max_iterations > 0) ? ctx->limits.max_iterations : 10;
    int max_segments = (ctx->auto_continue && ctx->limits.max_segments > 0)
                           ? ctx->limits.max_segments
                           : 1;

    ctx->stats.segments_used = 1;
    ctx->stats.budget_reason[0] = '\0';
    snprintf(ctx->stats.finish_reason, sizeof(ctx->stats.finish_reason), "stop");

    /* Per-execution calendar clock (JeikCode StatusReminderHook convention):
     * appended to the BOTTOM of the system prompt so the model can resolve
     * relative dates ("yesterday", "last week") into concrete dates. System
     * prompt edits stay wire-level (no extra user message, no history
     * pollution); the <runtime-notice> wrapper keeps the model from reading
     * the injected line as part of the persona's own instructions. */
    if (env->msgs && env->mc > 0 && env->msgs[0].role &&
        strcmp(env->msgs[0].role, "system") == 0 && env->msgs[0].content) {
        char date_line[128];
        time_t now = time(NULL);
        struct tm tm_local;
        if (localtime_r(&now, &tm_local) != NULL &&
            strftime(date_line, sizeof(date_line),
                     "<runtime-notice>Current date: %Y-%m-%d (%A).</runtime-notice>",
                     &tm_local) > 0) {
            size_t clen = strlen(env->msgs[0].content);
            char*  grown = (char*)realloc((void*)env->msgs[0].content, clen + strlen(date_line) + 2);
            if (grown) {
                grown[clen] = '\n';
                memcpy(grown + clen + 1, date_line, strlen(date_line) + 1);
                env->msgs[0].content = grown;
            }
        }
    }

    loop_segment_state_t seg;
    loop_segment_state_init(&seg);
    int seg_start = ctx->stats.iterations_done;
    bool text_produced = false;

    for (;;) {
        ai_runtime_status_set(&status, AI_RUNTIME_ERR_OK, "OK", NULL);
        loop_segment_result_t res = loop_run_segment(pool,
                                                     ctx,
                                                     env,
                                                     cbs,
                                                     user_data,
                                                     bridge,
                                                     tc_record,
                                                     &seg,
                                                     seg_start,
                                                     segment_cap,
                                                     start_ts,
                                                     &status);

        if (res.outcome == LOOP_SEG_FINAL_TEXT) {
            text_produced = true;
            break;
        }
        if (res.outcome == LOOP_SEG_CANCELLED || res.outcome == LOOP_SEG_MODEL_ERROR) {
            break;
        }
        if (res.outcome == LOOP_SEG_ERROR) {
            if (!res.model_call_failed && !loop_is_cancelled(ctx->cancel_token) &&
                (status.code == AI_RUNTIME_ERR_TIMEOUT || status.code == AI_RUNTIME_ERR_TOOL ||
                 status.code == AI_RUNTIME_ERR_CONTEXT_OVERFLOW)) {
                text_produced = run_visible_wrap(
                    pool, ctx, env, bridge, tc_record, cbs, user_data, &status);
            }
            break;
        }
        if (res.outcome == LOOP_SEG_BUDGET) {
            snprintf(ctx->stats.budget_reason,
                     sizeof(ctx->stats.budget_reason),
                     "%s",
                     stop_to_budget_reason(res.stop));
            if (status.code == AI_RUNTIME_ERR_OK) {
                set_budget_stop_status(
                    &ctx->limits, &ctx->stats, res.stop, ctx->stats.elapsed_ms, &status);
            }
            text_produced = run_visible_wrap(
                pool, ctx, env, bridge, tc_record, cbs, user_data, &status);
            break;
        }

        /* LOOP_SEG_SEGMENT_LIMIT */
        if (loop_is_cancelled(ctx->cancel_token)) {
            ai_runtime_status_set(&status,
                                  AI_RUNTIME_ERR_CANCELLED,
                                  "Execution cancelled",
                                  "Cancellation requested");
            break;
        }
        ctx->stats.elapsed_ms = loop_segment_elapsed_ms(start_ts);
        ai_runtime_limit_stop_t gstop =
            loop_segment_classify_budget(&ctx->limits, &ctx->stats, ctx->stats.elapsed_ms);
        if (!ctx->auto_continue && gstop == AI_RUNTIME_LIMIT_STOP_TOOL_BUDGET) {
            gstop = AI_RUNTIME_LIMIT_STOP_NONE;
        }
        if (gstop != AI_RUNTIME_LIMIT_STOP_NONE) {
            snprintf(ctx->stats.budget_reason,
                     sizeof(ctx->stats.budget_reason),
                     "%s",
                     stop_to_budget_reason(gstop));
            set_budget_stop_status(
                &ctx->limits, &ctx->stats, gstop, ctx->stats.elapsed_ms, &status);
            text_produced = run_visible_wrap(
                pool, ctx, env, bridge, tc_record, cbs, user_data, &status);
            break;
        }

        if (!ctx->auto_continue) {
            if (status.code == AI_RUNTIME_ERR_OK) {
                char max_detail[256];
                snprintf(max_detail,
                         sizeof(max_detail),
                         "Max turns reached (%d/%d) — reply 'continue' or raise max_turns "
                         "(--max-turns N / pico-agent config set max_turns N)",
                         ctx->stats.iterations_done,
                         segment_cap);
                ai_runtime_status_set(&status,
                                      AI_RUNTIME_ERR_TIMEOUT,
                                      "Execution finished without final text response",
                                      max_detail);
            }
            snprintf(ctx->stats.budget_reason, sizeof(ctx->stats.budget_reason), "max_turns");
            text_produced = run_visible_wrap(
                pool, ctx, env, bridge, tc_record, cbs, user_data, &status);
            break;
        }

        if (ctx->stats.segments_used >= max_segments) {
            snprintf(ctx->stats.budget_reason, sizeof(ctx->stats.budget_reason), "max_segments");
            char seg_detail[256];
            snprintf(seg_detail,
                     sizeof(seg_detail),
                     "Segment limit reached (%d/%d segments) — send 'continue' to start a new turn",
                     ctx->stats.segments_used,
                     max_segments);
            ai_runtime_status_set(&status,
                                  AI_RUNTIME_ERR_TIMEOUT,
                                  "Execution finished without final text response",
                                  seg_detail);
            text_produced = run_visible_wrap(
                pool, ctx, env, bridge, tc_record, cbs, user_data, &status);
            break;
        }

        /* Hidden checkpoint phase */
        if (ctx->enable_coding_tools) {
            loop_segment_maybe_compact_mid_turn(ctx, env, &seg, cbs, user_data);
        }
        (void)loop_append_user_notice(&env->msgs, &env->mc, k_ckpt_prompt);
        loop_tool_free_out_t ckpt = {0};
        bool ckpt_ok = loop_tool_free_call(env,
                                           ctx,
                                           LOOP_TOOL_FREE_HIDDEN,
                                           NULL,
                                           &env->msgs,
                                           &env->mc,
                                           NULL,
                                           NULL,
                                           NULL,
                                           &ckpt);
        if (!ckpt_ok || ckpt.got_tool_call) {
            free(ckpt.text);
            if (loop_is_cancelled(ctx->cancel_token)) {
                ai_runtime_status_set(&status,
                                      AI_RUNTIME_ERR_CANCELLED,
                                      "Execution cancelled",
                                      "Cancellation requested");
            } else if (ckpt.rc != 0) {
                const char* emsg = ckpt.err_msg[0] ? ckpt.err_msg : "Hidden checkpoint model call failed";
                int timed_out = loop_is_timeout_error_msg(emsg);
                ai_runtime_status_set(&status,
                                      timed_out ? AI_RUNTIME_ERR_TIMEOUT : AI_RUNTIME_ERR_MODEL,
                                      timed_out ? "AI model request timed out"
                                                : "AI model request failed",
                                      emsg);
            } else if (ckpt.got_tool_call) {
                ai_runtime_status_set(&status,
                                      AI_RUNTIME_ERR_MODEL,
                                      "Hidden checkpoint returned tool calls",
                                      "Hidden checkpoint returned tool calls");
            } else {
                ai_runtime_status_set(&status,
                                      AI_RUNTIME_ERR_MODEL,
                                      "Empty checkpoint response",
                                      "Empty checkpoint response");
            }
            break;
        }

        if (!append_assistant_summary(&env->msgs, &env->mc, ckpt.text)) {
            ai_runtime_status_set(&status,
                                  AI_RUNTIME_ERR_TOOL,
                                  "Out of memory appending checkpoint summary",
                                  NULL);
            break;
        }
        if (!loop_append_user_notice(&env->msgs, &env->mc, k_continuation_notice)) {
            ai_runtime_status_set(&status,
                                  AI_RUNTIME_ERR_TOOL,
                                  "Out of memory appending continuation notice",
                                  NULL);
            break;
        }
        /* Reset Responses chaining so next segment is self-contained. */
        env->active_response_id[0] = '\0';
        env->chained_msg_idx = 0;

        ctx->stats.elapsed_ms = loop_segment_elapsed_ms(start_ts);
        if (loop_is_cancelled(ctx->cancel_token)) {
            ai_runtime_status_set(&status,
                                  AI_RUNTIME_ERR_CANCELLED,
                                  "Execution cancelled",
                                  "Cancellation requested");
            break;
        }
        ai_runtime_limit_stop_t post_stop =
            loop_segment_classify_budget(&ctx->limits, &ctx->stats, ctx->stats.elapsed_ms);
        if (post_stop != AI_RUNTIME_LIMIT_STOP_NONE) {
            snprintf(ctx->stats.budget_reason,
                     sizeof(ctx->stats.budget_reason),
                     "%s",
                     stop_to_budget_reason(post_stop));
            set_budget_stop_status(
                &ctx->limits, &ctx->stats, post_stop, ctx->stats.elapsed_ms, &status);
            text_produced = run_visible_wrap(
                pool, ctx, env, bridge, tc_record, cbs, user_data, &status);
            break;
        }

        if (cbs && cbs->on_segment) {
            cbs->on_segment(ctx->stats.segments_used,
                            max_segments,
                            res.local_iterations,
                            ctx->stats.iterations_done,
                            &ctx->stats,
                            user_data);
        }

        ctx->stats.segments_used++;
        loop_segment_state_init(&seg);
        seg_start = ctx->stats.iterations_done;
    }

    if (out_text_produced) {
        *out_text_produced = text_produced;
    }
    if (out_status) {
        *out_status = status;
    }
    return status;
}

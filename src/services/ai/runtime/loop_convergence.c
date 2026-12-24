/**
 * @file loop_convergence.c
 * @brief AI Runtime streaming entry wrapper around segmented execution.
 */
#include "services/ai/runtime/loop_segment_internal.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_types.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

ai_runtime_status_t
ai_runtime_execute_stream(csilk_db_pool_t*              pool,
                          ai_runtime_context_t*         ctx,
                          const ai_runtime_callbacks_t* cbs,
                          void*                         user_data)
{
    ai_runtime_status_t status = {0};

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

    csilk_json_t* tc_record = csilk_json_array();
    struct timespec start_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);

    int max_turns = (ctx->limits.max_iterations > 0) ? ctx->limits.max_iterations : 10;
    if (ctx->enable_coding_tools && !ctx->limits_explicit) {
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

    bool text_produced = false;
    status = loop_run_segments(
        pool, ctx, &env, cbs, user_data, &bridge, tc_record, &start_ts, &text_produced, &status);

    /* Persist partial assistant text and reasoning from interrupted/timed-out turns */
    if (!text_produced && pool && ctx->session_id > 0 &&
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
    }

    loop_finalize_trace(env.trace,
                        env.auto_created_trace,
                        pool,
                        env.eff_price_in,
                        env.eff_price_out,
                        ctx->stats.prompt_tokens,
                        ctx->stats.completion_tokens,
                        &ctx->stats,
                        &status);

    loop_notify_final_status(&status, &ctx->stats, cbs, user_data);

    free(bridge.accumulated);
    free(bridge.thinking_accumulated);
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

/**
 * @file loop_segment_compact.c
 * @brief Mid-turn context compaction for the runtime loop: Tier-1 micro
 *        (cache-friendly stub) passes, hard-threshold synchronous compaction
 *        with async precompute harvesting, and the background precompute kick.
 *        Extracted from loop_segment_helpers.c (file-size split); the small
 *        notice/nudge helpers remain in the parent TU.
 */
#include "services/ai/runtime/loop_segment_internal.h"
#include "services/ai/coding/compact/coding_compact.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void
loop_segment_maybe_compact_mid_turn(ai_runtime_context_t*         ctx,
                                    loop_exec_env_t*              env,
                                    loop_segment_state_t*         seg,
                                    const ai_runtime_callbacks_t* cbs,
                                    void*                         user_data)
{
    if (!ctx || !env || !env->msgs || env->mc == 0 || !ctx->enable_coding_tools || !seg) {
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

    /* Shared compaction options for this iteration (mid-turn kick/apply and
     * the hard-threshold synchronous path use the same configuration). */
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

    size_t      byte_th = (size_t)ctx_win * 3;
    if (byte_th > 262144) {
        byte_th = 262144; /* Cap at 256 KB so 400K-1M windows still micro-compact early */
    }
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

    /* Tier-1 mid-turn micro-compaction (cache-friendly, JeikCode-style).
     * Each segment runs at most ONE mid-turn stub pass: stubbing is cheap and
     * monotonic, but every pass still rewrites historical bytes and therefore
     * re-breaks the provider prefix cache once. Cap the soft token threshold
     * at 128K so huge-window models do not wait until 700K tokens to trim old
     * bulky tool outputs, and require >= 4KB per stubbed output so the single
     * cache break pays for itself. */
    int    soft_pct = (pct_th > 20) ? (pct_th - 10) : 50;
    size_t soft_tok_th = (size_t)ctx_win * (size_t)soft_pct / 100;
    if (soft_tok_th > 128000) {
        soft_tok_th = 128000;
    }
    if (seg->mid_turn_micro_done < 1 &&
        (eff_tok >= soft_tok_th || total_bytes > byte_th)) {
        size_t bytes_saved = 0;
        size_t bytes_before = 0;
        size_t bytes_after = 0;
        size_t pruned = coding_compact_micro_ai_messages(
            env->msgs, env->mc, 6, 4096, &bytes_saved, &bytes_before, &bytes_after);
        if (pruned > 0) {
            seg->mid_turn_micro_done++;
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
        seg->full_compacts_done < 3) {
        coding_compact_result_t cres;
        bool                    applied = false;
        size_t                  applied_msgs = 0;
        size_t                  applied_tok_before = 0;
        size_t                  applied_tok_after = 0;
        char*                   applied_summary = NULL;
        char                    applied_trigger[24] = {0};
        char                    applied_strategy_name[24] = {0};

        /* Async pre-compute path: if a background summary is ready, apply it
         * without a synchronous LLM call. The summary was generated from an
         * older message snapshot; the split is recomputed against the CURRENT
         * history and the net-loss guard inside the apply seam rejects a
         * summary that no longer helps. */
        char*  pc_summary = NULL;
        size_t pc_tokens = 0;
        bool   pc_ready = false;
        if (ctx->compact_session_id[0]) {
            pc_ready = coding_compact_precompute_harvest_session(
                ctx->compact_session_id, env->msgs, env->mc, &pc_summary, &pc_tokens);
        }
        if (!pc_ready) {
            pc_ready = coding_compact_precompute_harvest(&pc_summary, &pc_tokens);
        }
        if (pc_ready && pc_summary) {
            if (coding_compact_ai_messages_precomputed(&env->msgs, &env->mc, &copts, pc_summary,
                                                       &cres) == 0 &&
                cres.compacted) {
                applied = true;
                applied_msgs = cres.messages_compacted;
                applied_tok_before = cres.tokens_before;
                applied_tok_after = cres.tokens_after;
                applied_summary = cres.summary ? strdup(cres.summary) : NULL;
                snprintf(applied_trigger, sizeof(applied_trigger), "%s", cres.trigger_name);
                snprintf(applied_strategy_name, sizeof(applied_strategy_name), "%s", cres.strategy_name);
            }
            coding_compact_result_free(&cres);
            free(pc_summary);
        }

        if (!applied) {
            if (coding_compact_ai_messages(&env->msgs, &env->mc, &copts, &cres) == 0 &&
                cres.compacted) {
                applied = true;
                applied_msgs = cres.messages_compacted;
                applied_tok_before = cres.tokens_before;
                applied_tok_after = cres.tokens_after;
                applied_summary = cres.summary ? strdup(cres.summary) : NULL;
                snprintf(applied_trigger, sizeof(applied_trigger), "%s", cres.trigger_name);
                snprintf(applied_strategy_name, sizeof(applied_strategy_name), "%s", cres.strategy_name);
            }
            coding_compact_result_free(&cres);
        }

        if (applied) {
            seg->full_compacts_done++;
            coding_compact_precompute_note_success();
            env->had_full_compact = true;
            snprintf(env->last_compact_trigger, sizeof(env->last_compact_trigger), "%s", applied_trigger);
            snprintf(env->last_compact_strategy, sizeof(env->last_compact_strategy), "%s", applied_strategy_name);
            env->last_compact_messages = applied_msgs;
            env->last_compact_tokens_before = applied_tok_before;
            env->last_compact_tokens_after = applied_tok_after;
            ctx->stats.last_prompt_tokens = 0;
            ctx->stats.last_cached_tokens = 0;
            env->active_response_id[0] = '\0';
            env->chained_msg_idx = 0;
            if (cbs && cbs->on_compact) {
                cbs->on_compact(applied_trigger,
                                applied_strategy_name,
                                applied_msgs,
                                applied_tok_before,
                                applied_tok_after,
                                applied_summary,
                                user_data);
            }
            free(applied_summary);
        }
    } else if (coding_compact_precompute_enabled() && !coding_compact_precompute_breaker_open() &&
               seg->precompute_kicked < 1 &&
               eff_tok >= (size_t)ctx_win * (size_t)soft_pct / 100) {
        /* Kick the background summary once per segment ONLY when the window is
         * approaching the soft threshold (the same signal that arms Tier-1
         * micro-compaction): the worker generates the LLM handoff while the
         * main loop keeps running, so the eventual apply at the hard threshold
         * costs no synchronous LLM latency. Gating on the soft threshold
         * avoids firing a background LLM call on every short conversation
         * (which would waste tokens and pollute request accounting). */
        size_t sys_end = 0;
        while (sys_end < env->mc && env->msgs[sys_end].role &&
               strcmp(env->msgs[sys_end].role, "system") == 0) {
            sys_end++;
        }
        size_t summarize_end = 0;
        bool   giant_turn_split = false;
        bool   have_target = coding_compact_compute_precompute_target_ai(
            env->msgs, env->mc, sys_end, est_tok, &copts, &summarize_end, &giant_turn_split);
        (void)giant_turn_split;
        if (!have_target) {
            summarize_end = coding_compact_compute_split_ai_pub(
                env->msgs, env->mc, sys_end, est_tok, &copts);
        }
        if (summarize_end > sys_end &&
            coding_compact_precompute_kick(env->msgs, env->mc, sys_end, summarize_end, &copts,
                                           ctx->compact_session_id)) {
            seg->precompute_kicked++;
        }
    }
}
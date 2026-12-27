#include "services/ai/coding/compact/coding_compact_priv.h"
#include "services/ai/coding/compact/coding_compact_ai_internal.h"
#include "services/ai/coding/hooks/coding_hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Shared full-compaction implementation for the live AI-message array.
 * `precomputed_summary` (optional, owned by caller) skips the LLM summary
 * call: when set it is used as-is (subject to the net-loss guard below),
 * which is how the async pre-compute path applies its background result. */
int
coding_compact_ai_messages_impl(csilk_ai_message_t**            msgs_pptr,
                                size_t*                         mc_ptr,
                                const coding_compact_options_t* opts,
                                coding_compact_result_t*        out_res,
                                char*                           precomputed_summary)
{
    coding_compact_options_t def_opts;
    if (!opts) {
        coding_compact_options_init(&def_opts);
        opts = &def_opts;
    }
    if (!msgs_pptr || !*msgs_pptr || !mc_ptr) {
        if (out_res) {
            coding_compact_init_result(out_res, opts->trigger, 0, 0);
        }
        return -1;
    }

    csilk_ai_message_t*     msgs = *msgs_pptr;
    size_t                  n = *mc_ptr;
    size_t                  tok_before = coding_compact_estimate_ai_messages_tokens(msgs, n);
    coding_compact_result_t local_res;
    coding_compact_init_result(&local_res, opts->trigger, n, tok_before);

    size_t sys_end = 0;
    while (sys_end < n && msgs[sys_end].role && strcmp(msgs[sys_end].role, "system") == 0) {
        sys_end++;
    }

    size_t summarize_end = coding_compact_compute_split_ai(msgs, n, sys_end, tok_before, opts);
    if (summarize_end <= sys_end || coding_compact_is_cancelled(opts)) {
        if (out_res) {
            *out_res = local_res;
        }
        return 0;
    }

    if (opts->run_hooks && opts->workspace_root && opts->workspace_root[0]) {
        char reason[256] = {0};
        if (!coding_hooks_run_pre_compact(opts->workspace_root,
                                          opts->session_id,
                                          local_res.trigger_name,
                                          n,
                                          tok_before,
                                          opts->focus,
                                          reason,
                                          sizeof(reason))) {
            local_res.blocked_by_hook = true;
            snprintf(local_res.block_reason,
                     sizeof(local_res.block_reason),
                     "%s",
                     reason[0] ? reason : "Blocked by PreCompact hook (exit 2)");
            if (out_res) {
                *out_res = local_res;
            }
            return 0;
        }
    }
    if (coding_compact_is_cancelled(opts)) {
        if (out_res) {
            *out_res = local_res;
        }
        return 0;
    }

    coding_compact_touched_files_t tf;
    coding_compact_collect_touched_files_ai(&tf, msgs, sys_end, summarize_end, opts->modified_files_summary);

    size_t compacted_slice_tok = coding_compact_estimate_ai_messages_tokens(&msgs[sys_end],
                                                                            summarize_end - sys_end);

    char*                     final_summary = NULL;
    coding_compact_strategy_t strategy = CODING_COMPACT_STRATEGY_HEURISTIC;
    bool                      precomputed = false;
    if (precomputed_summary && precomputed_summary[0]) {
        /* Async pre-compute path: the summary was generated from an older
         * message snapshot. Validate it against the CURRENT window before use
         * (net-loss guard): reject when the compacted slice is large and the
         * summary does not actually shrink it. On rejection fall through to
         * the heuristic (NOT to a synchronous LLM call — the whole point of
         * precompute is to avoid blocking on one). */
        if (compacted_slice_tok < 2048 ||
            coding_compact_estimate_text_tokens(precomputed_summary) < compacted_slice_tok) {
            final_summary = strdup(precomputed_summary);
            if (final_summary) {
                strategy = CODING_COMPACT_STRATEGY_LLM;
                precomputed = true;
            }
        }
    }
    if (!final_summary && !precomputed && opts->allow_llm) {
        char* transcript = coding_compact_build_transcript_ai(msgs, sys_end, summarize_end, opts, &tf);
        if (transcript) {
            final_summary = coding_compact_run_llm_summary(transcript, opts);
            free(transcript);
            if (coding_compact_is_cancelled(opts)) {
                free(final_summary);
                if (out_res) {
                    *out_res = local_res;
                }
                return 0;
            }
            if (final_summary && compacted_slice_tok >= 2048 &&
                coding_compact_estimate_text_tokens(final_summary) >= compacted_slice_tok) {
                free(final_summary);
                final_summary = NULL;
            }
            if (final_summary) {
                strategy = CODING_COMPACT_STRATEGY_LLM;
            }
        }
    }
    if (coding_compact_is_cancelled(opts)) {
        free(final_summary);
        if (out_res) {
            *out_res = local_res;
        }
        return 0;
    }
    if (!final_summary && precomputed) {
        /* Precompute path with a rejected (net-loss) summary: do NOT fall back
         * to the heuristic — the whole point of precompute is to avoid a
         * synchronous LLM call, and a heuristic summary of an already-large
         * window can itself grow the history. Return a no-op so the caller
         * falls back to the synchronous compaction path instead. */
        if (out_res) {
            *out_res = local_res;
        }
        return 0;
    }
    if (!final_summary) {
        final_summary = coding_compact_build_heuristic_summary_ai(msgs, sys_end, summarize_end, opts, &tf);
        strategy = CODING_COMPACT_STRATEGY_HEURISTIC;
    }
    if (!final_summary) {
        if (out_res) {
            *out_res = local_res;
        }
        return -1;
    }

    char* summary_for_msg = strdup(final_summary);
    if (!summary_for_msg) {
        free(final_summary);
        if (out_res) {
            *out_res = local_res;
        }
        return -1;
    }

    size_t tail_count = n - summarize_end;
    bool   need_bridge = false;
    if (tail_count > 0 && msgs[summarize_end].role &&
        strcmp(msgs[summarize_end].role, "user") == 0) {
        need_bridge = true;
    }
    size_t new_mc = sys_end + 1 + (need_bridge ? 1 : 0) + tail_count;
    char*  bridge_copy = NULL;
    if (need_bridge) {
        bridge_copy =
            strdup("Acknowledged. I have the compacted context and will continue from here.");
        if (!bridge_copy) {
            need_bridge = false;
            new_mc = sys_end + 1 + tail_count;
        }
    }
    if (need_bridge && new_mc > n) {
        csilk_ai_message_t* grown =
            (csilk_ai_message_t*)realloc(msgs, sizeof(csilk_ai_message_t) * new_mc);
        if (!grown) {
            free(bridge_copy);
            bridge_copy = NULL;
            need_bridge = false;
            new_mc = sys_end + 1 + tail_count;
        } else {
            msgs = grown;
            *msgs_pptr = grown;
        }
    }

    size_t compacted_cnt = summarize_end - sys_end;
    for (size_t i = sys_end; i < summarize_end; i++) {
        coding_compact_free_ai_message_contents(&msgs[i]);
    }
    size_t dst_tail = sys_end + 1 + (need_bridge ? 1 : 0);
    if (tail_count > 0 && dst_tail != summarize_end) {
        memmove(&msgs[dst_tail],
                &msgs[summarize_end],
                tail_count * sizeof(csilk_ai_message_t));
    }
    msgs[sys_end] = (csilk_ai_message_t){
        .role = coding_compact_role_literal("user"),
        .content = summary_for_msg,
        .tool_call_id = NULL,
        .tool_calls = NULL,
        .tool_call_count = 0,
    };
    if (need_bridge) {
        msgs[sys_end + 1] = (csilk_ai_message_t){
            .role = coding_compact_role_literal("assistant"),
            .content = bridge_copy,
            .tool_call_id = NULL,
            .tool_calls = NULL,
            .tool_call_count = 0,
        };
    }
    *mc_ptr = new_mc;

    size_t tok_after = coding_compact_estimate_ai_messages_tokens(msgs, new_mc);
    local_res.strategy = strategy;
    snprintf(local_res.strategy_name,
             sizeof(local_res.strategy_name),
             "%s",
             coding_compact_strategy_to_string(strategy));
    local_res.compacted = true;
    local_res.messages_after = new_mc;
    local_res.messages_compacted = compacted_cnt;
    local_res.tokens_after = tok_after;
    local_res.summary = final_summary;

    if (opts->run_hooks && opts->workspace_root && opts->workspace_root[0]) {
        coding_hooks_run_post_compact(opts->workspace_root,
                                      opts->session_id,
                                      local_res.trigger_name,
                                      local_res.strategy_name,
                                      local_res.messages_compacted,
                                      local_res.tokens_before,
                                      local_res.tokens_after,
                                      local_res.summary);
    }

    if (out_res) {
        *out_res = local_res;
    } else {
        coding_compact_result_free(&local_res);
    }
    return 0;
}

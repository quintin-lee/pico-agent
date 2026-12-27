#include "services/ai/coding/compact/coding_compact_priv.h"
#include "services/ai/coding/compact/coding_compact_ai_internal.h"
#include "services/ai/coding/hooks/coding_hooks.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>


const char*
coding_compact_role_literal(const char* r)
{
    if (!r) {
        return "user";
    }
    if (strcmp(r, "system") == 0) {
        return "system";
    }
    if (strcmp(r, "assistant") == 0) {
        return "assistant";
    }
    if (strcmp(r, "tool") == 0) {
        return "tool";
    }
    return "user";
}

/* Full compaction entrypoints                                                */
/* -------------------------------------------------------------------------- */

bool
coding_compact_is_cancelled(const coding_compact_options_t* opts)
{
    return opts && opts->cancel_token && *(opts->cancel_token);
}

void
coding_compact_init_result(coding_compact_result_t* out, coding_compact_trigger_t trigger, size_t n, size_t tok)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->strategy = CODING_COMPACT_STRATEGY_NONE;
    out->messages_before = n;
    out->messages_after = n;
    out->tokens_before = tok;
    out->tokens_after = tok;
    snprintf(out->trigger_name, sizeof(out->trigger_name), "%s", coding_compact_trigger_to_string(trigger));
    snprintf(out->strategy_name, sizeof(out->strategy_name), "none");
}

int
coding_compact_history(csilk_json_t**                  history_ptr,
                       const coding_compact_options_t* opts,
                       coding_compact_result_t*        out_res)
{
    coding_compact_options_t def_opts;
    if (!opts) {
        coding_compact_options_init(&def_opts);
        opts = &def_opts;
    }
    if (!history_ptr || !*history_ptr || !csilk_json_is_array(*history_ptr)) {
        if (out_res) {
            coding_compact_init_result(out_res, opts->trigger, 0, 0);
        }
        return -1;
    }

    csilk_json_t* old = *history_ptr;
    size_t        n = csilk_json_array_size(old);
    size_t        tok_before = coding_compact_estimate_history_tokens(old);
    coding_compact_result_t local_res;
    coding_compact_init_result(&local_res, opts->trigger, n, tok_before);

    size_t sys_end = 0;
    while (sys_end < n && coding_compact_json_msg_is_role(csilk_json_array_get(old, sys_end), "system")) {
        sys_end++;
    }

    size_t summarize_end = coding_compact_compute_split_json(old, n, sys_end, tok_before, opts);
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
    coding_compact_collect_touched_files_json(&tf, old, sys_end, summarize_end, opts->modified_files_summary);

    size_t compacted_slice_tok = 0;
    for (size_t i = sys_end; i < summarize_end; i++) {
        compacted_slice_tok += coding_compact_estimate_json_msg_tokens(csilk_json_array_get(old, i));
    }

    char*                     final_summary = NULL;
    coding_compact_strategy_t strategy = CODING_COMPACT_STRATEGY_HEURISTIC;
    if (opts->allow_llm) {
        char* transcript = coding_compact_build_transcript_json(old, sys_end, summarize_end, opts, &tf);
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
    if (!final_summary) {
        final_summary = coding_compact_build_heuristic_summary_json(old, sys_end, summarize_end, opts, &tf);
        strategy = CODING_COMPACT_STRATEGY_HEURISTIC;
    }
    if (!final_summary) {
        if (out_res) {
            *out_res = local_res;
        }
        return -1;
    }

    bool need_bridge = false;
    if (summarize_end < n) {
        const csilk_json_t* first_tail = csilk_json_array_get(old, summarize_end);
        const char*         tail_role = first_tail ? csilk_json_get_string(first_tail, "role") : NULL;
        if (tail_role && strcmp(tail_role, "user") == 0) {
            need_bridge = true;
        }
    }

    csilk_json_t* next = csilk_json_array();
    for (size_t i = 0; i < sys_end; i++) {
        csilk_json_t* cp = csilk_json_copy(csilk_json_array_get(old, i));
        if (cp) {
            csilk_json_array_append(next, cp);
        }
    }

    size_t tok_after = coding_compact_estimate_text_tokens(final_summary) + 6;
    for (size_t i = 0; i < sys_end; i++) {
        tok_after += coding_compact_estimate_json_msg_tokens(csilk_json_array_get(old, i));
    }
    for (size_t i = summarize_end; i < n; i++) {
        tok_after += coding_compact_estimate_json_msg_tokens(csilk_json_array_get(old, i));
    }
    if (need_bridge) {
        tok_after += coding_compact_estimate_text_tokens(
                         "Acknowledged. I have the compacted context and will continue from here.") + 6;
    }

    size_t        compacted_cnt = summarize_end - sys_end;
    csilk_json_t* sum_msg = csilk_json_object();
    csilk_json_add_string(sum_msg, "role", "user");
    csilk_json_add_string(sum_msg, "content", final_summary);
    csilk_json_add_object(sum_msg,
                          "pico_compact",
                          coding_compact_build_meta_json(local_res.trigger_name,
                                                         coding_compact_strategy_to_string(strategy),
                                                         compacted_cnt,
                                                         tok_before,
                                                         tok_after,
                                                         opts->focus));
    csilk_json_array_append(next, sum_msg);

    if (need_bridge) {
        csilk_json_t* bridge = csilk_json_object();
        csilk_json_add_string(bridge, "role", "assistant");
        csilk_json_add_string(
            bridge,
            "content",
            "Acknowledged. I have the compacted context and will continue from here.");
        csilk_json_array_append(next, bridge);
    }

    for (size_t i = summarize_end; i < n; i++) {
        csilk_json_t* item = csilk_json_array_get(old, i);
        if (!item) {
            continue;
        }
        csilk_json_t* cp = csilk_json_copy(item);
        if (!cp) {
            size_t sl = 0;
            char*  ss = csilk_json_serialize(item, &sl);
            if (ss) {
                cp = csilk_json_parse(ss);
                free(ss);
            }
        }
        if (cp) {
            csilk_json_array_append(next, cp);
        }
    }

    csilk_json_free(old);
    *history_ptr = next;

    local_res.strategy = strategy;
    snprintf(local_res.strategy_name,
             sizeof(local_res.strategy_name),
             "%s",
             coding_compact_strategy_to_string(strategy));
    local_res.compacted = true;
    local_res.messages_after = csilk_json_array_size(next);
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

int
coding_compact_ai_messages(csilk_ai_message_t**            msgs_pptr,
                           size_t*                         mc_ptr,
                           const coding_compact_options_t* opts,
                           coding_compact_result_t*        out_res)
{
    return coding_compact_ai_messages_impl(msgs_pptr, mc_ptr, opts, out_res, NULL);
}

int
coding_compact_ai_messages_precomputed(csilk_ai_message_t**            msgs_pptr,
                                       size_t*                         mc_ptr,
                                       const coding_compact_options_t* opts,
                                       const char*                     summary,
                                       coding_compact_result_t*        out_res)
{
    return coding_compact_ai_messages_impl(msgs_pptr, mc_ptr, opts, out_res, (char*)summary);
}

size_t
coding_compact_compute_split_ai_pub(const csilk_ai_message_t*       msgs,
                                    size_t                          n,
                                    size_t                          sys_end,
                                    size_t                          tokens_before,
                                    const coding_compact_options_t* opts)
{
    return coding_compact_compute_split_ai(msgs, n, sys_end, tokens_before, opts);
}

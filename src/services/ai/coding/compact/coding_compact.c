#include "services/ai/coding/compact/coding_compact_priv.h"
#include "services/ai/coding/hooks/coding_hooks.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>


static const char*
compact_role_literal(const char* r)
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

/* Safe split-point calculation (protects assistant.tool_calls + tool pairs)  */
/* -------------------------------------------------------------------------- */

static bool
json_msg_is_role(const csilk_json_t* m, const char* role)
{
    const char* r = m ? csilk_json_get_string(m, "role") : NULL;
    return r && strcmp(r, role) == 0;
}

static bool
json_msg_has_tool_calls(const csilk_json_t* m)
{
    const csilk_json_t* tcs = m ? csilk_json_get_array(m, "tool_calls") : NULL;
    return tcs && csilk_json_is_array(tcs) && csilk_json_array_size(tcs) > 0;
}

static size_t
compute_split_end_generic(size_t                          n,
                          size_t                          sys_end,
                          size_t                          tokens_before,
                          const coding_compact_options_t* opts,
                          bool (*is_tool_fn)(const void* ctx, size_t idx),
                          bool (*has_tcs_fn)(const void* ctx, size_t idx),
                          size_t (*tok_fn)(const void* ctx, size_t idx),
                          const void* ctx)
{
    if (n <= sys_end) {
        return sys_end;
    }
    size_t non_sys = n - sys_end;
    int    ctx_win = coding_compact_resolve_context_window_for_model(
        opts ? opts->context_window : 0, opts ? opts->model : NULL);
    size_t keep_budget = (opts && opts->keep_recent_tokens > 0)
                             ? opts->keep_recent_tokens
                             : ((size_t)ctx_win / 6 < 16000 ? (size_t)ctx_win / 6 : 16000);
    size_t keep_min = (opts && opts->keep_min_messages > 0) ? opts->keep_min_messages : 4;
    coding_compact_trigger_t trigger = opts ? opts->trigger : CODING_COMPACT_TRIGGER_MANUAL;

    if (non_sys <= keep_min) {
        if (trigger == CODING_COMPACT_TRIGGER_OVERFLOW && non_sys >= 2) {
            keep_min = 1;
        } else if (trigger == CODING_COMPACT_TRIGGER_MANUAL && non_sys >= 2 &&
                   tokens_before > keep_budget) {
            keep_min = 1;
        } else {
            return sys_end; /* no-op */
        }
    }

    /* Walk backwards keeping at least keep_min messages while fitting keep_budget */
    size_t kept_msgs = 0;
    size_t kept_tok = 0;
    size_t split = n;
    if (tokens_before <= keep_budget && non_sys > keep_min) {
        split = n - keep_min;
        kept_msgs = keep_min;
        for (size_t idx = split; idx < n; idx++) {
            kept_tok += tok_fn(ctx, idx);
        }
    } else {
        for (size_t idx = n; idx > sys_end; idx--) {
            size_t mt = tok_fn(ctx, idx - 1);
            if (kept_msgs < keep_min) {
                kept_tok += mt;
                kept_msgs++;
                split = idx - 1;
                continue;
            }
            if (kept_tok + mt > keep_budget) {
                break;
            }
            kept_tok += mt;
            kept_msgs++;
            split = idx - 1;
        }
        if (split <= sys_end && non_sys > keep_min) {
            split = n - keep_min;
            kept_msgs = keep_min;
            kept_tok = 0;
            for (size_t idx = split; idx < n; idx++) {
                kept_tok += tok_fn(ctx, idx);
            }
        }
    }

    /* If even the minimum tail exceeds 2x keep_budget, shrink tail down to 2 (or 1 on overflow) */
    size_t hard_min = (trigger == CODING_COMPACT_TRIGGER_OVERFLOW) ? 1 : 2;
    while (kept_msgs > hard_min && kept_tok > keep_budget * 2 && split < n) {
        kept_tok -= tok_fn(ctx, split);
        split++;
        kept_msgs--;
    }

    /* CRITICAL: never split inside an assistant(tool_calls) + tool reply group */
    while (split < n && is_tool_fn(ctx, split)) {
        split++;
    }
    if (split >= n) {
        /* Try stepping back before the parent assistant(tool_calls) of the last tool group */
        split = n;
        while (split > sys_end && is_tool_fn(ctx, split - 1)) {
            split--;
        }
        if (split > sys_end && has_tcs_fn(ctx, split - 1)) {
            split--;
        }
    }
    /* If the message right before split is assistant(tool_calls) and split has matching tool */
    if (split > sys_end && has_tcs_fn(ctx, split - 1) && split < n && is_tool_fn(ctx, split)) {
        while (split < n && is_tool_fn(ctx, split)) {
            split++;
        }
    }
    /* Final safety: do not leave a dangling assistant(tool_calls) immediately before split */
    if (split <= sys_end) {
        return sys_end;
    }
    return split;
}

static bool
json_is_tool_cb(const void* ctx, size_t idx)
{
    return json_msg_is_role(csilk_json_array_get((const csilk_json_t*)ctx, idx), "tool");
}

static bool
json_has_tcs_cb(const void* ctx, size_t idx)
{
    return json_msg_has_tool_calls(csilk_json_array_get((const csilk_json_t*)ctx, idx));
}

static size_t
json_tok_cb(const void* ctx, size_t idx)
{
    return coding_compact_estimate_json_msg_tokens(csilk_json_array_get((const csilk_json_t*)ctx, idx));
}

static bool
ai_is_tool_cb(const void* ctx, size_t idx)
{
    const csilk_ai_message_t* msgs = (const csilk_ai_message_t*)ctx;
    return msgs[idx].role && strcmp(msgs[idx].role, "tool") == 0;
}

static bool
ai_has_tcs_cb(const void* ctx, size_t idx)
{
    const csilk_ai_message_t* msgs = (const csilk_ai_message_t*)ctx;
    return msgs[idx].tool_call_count > 0;
}

static size_t
ai_tok_cb(const void* ctx, size_t idx)
{
    const csilk_ai_message_t* msgs = (const csilk_ai_message_t*)ctx;
    return coding_compact_estimate_ai_messages_tokens(&msgs[idx], 1);
}

/* -------------------------------------------------------------------------- */
/* Full compaction entrypoints                                                */
/* -------------------------------------------------------------------------- */

static void
init_result(coding_compact_result_t* out, coding_compact_trigger_t trigger, size_t n, size_t tok)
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
            init_result(out_res, opts->trigger, 0, 0);
        }
        return -1;
    }

    csilk_json_t* old = *history_ptr;
    size_t        n = csilk_json_array_size(old);
    size_t        tok_before = coding_compact_estimate_history_tokens(old);
    coding_compact_result_t local_res;
    init_result(&local_res, opts->trigger, n, tok_before);

    size_t sys_end = 0;
    while (sys_end < n && json_msg_is_role(csilk_json_array_get(old, sys_end), "system")) {
        sys_end++;
    }

    size_t summarize_end = compute_split_end_generic(
        n, sys_end, tok_before, opts, json_is_tool_cb, json_has_tcs_cb, json_tok_cb, old);
    if (summarize_end <= sys_end) {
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

    coding_compact_touched_files_t tf;
    coding_compact_collect_touched_files_json(&tf, old, sys_end, summarize_end, opts->modified_files_summary);

    char*                     final_summary = NULL;
    coding_compact_strategy_t strategy = CODING_COMPACT_STRATEGY_HEURISTIC;
    if (opts->allow_llm) {
        char* transcript = coding_compact_build_transcript_json(old, sys_end, summarize_end, opts, &tf);
        if (transcript) {
            final_summary = coding_compact_run_llm_summary(transcript, opts);
            free(transcript);
            if (final_summary) {
                strategy = CODING_COMPACT_STRATEGY_LLM;
            }
        }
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

    size_t        compacted_cnt = summarize_end - sys_end;
    csilk_json_t* sum_msg = csilk_json_object();
    csilk_json_add_string(sum_msg, "role", "user");
    csilk_json_add_string(sum_msg, "content", final_summary);
    csilk_json_t* meta = csilk_json_object();
    csilk_json_add_int(meta, "version", 1);
    csilk_json_add_string(meta, "trigger", local_res.trigger_name);
    csilk_json_add_string(meta, "strategy", coding_compact_strategy_to_string(strategy));
    csilk_json_add_number(meta, "compacted_messages", (double)compacted_cnt);
    csilk_json_add_number(meta, "tokens_before", (double)tok_before);
    csilk_json_add_number(meta, "tokens_after", (double)tok_after);
    csilk_json_add_number(meta, "timestamp", (double)time(NULL));
    if (opts->focus && opts->focus[0]) {
        csilk_json_add_string(meta, "focus", opts->focus);
    }
    csilk_json_add_object(sum_msg, "pico_compact", meta);
    csilk_json_array_append(next, sum_msg);

    if (summarize_end < n) {
        const csilk_json_t* first_tail = csilk_json_array_get(old, summarize_end);
        const char*         tail_role = first_tail ? csilk_json_get_string(first_tail, "role") : NULL;
        if (tail_role && strcmp(tail_role, "user") == 0) {
            csilk_json_t* bridge = csilk_json_object();
            csilk_json_add_string(bridge, "role", "assistant");
            csilk_json_add_string(
                bridge,
                "content",
                "Acknowledged. I have the compacted context and will continue from here.");
            csilk_json_array_append(next, bridge);
            tok_after += 16;
        }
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

static void
free_ai_message_contents(csilk_ai_message_t* m)
{
    if (!m) {
        return;
    }
    free((void*)m->content);
    free((void*)m->tool_call_id);
    if (m->tool_calls) {
        for (size_t j = 0; j < m->tool_call_count; j++) {
            free(m->tool_calls[j].id);
            free(m->tool_calls[j].name);
            free(m->tool_calls[j].arguments);
        }
        free(m->tool_calls);
    }
    m->content = NULL;
    m->tool_call_id = NULL;
    m->tool_calls = NULL;
    m->tool_call_count = 0;
}

int
coding_compact_ai_messages(csilk_ai_message_t**            msgs_pptr,
                           size_t*                         mc_ptr,
                           const coding_compact_options_t* opts,
                           coding_compact_result_t*        out_res)
{
    coding_compact_options_t def_opts;
    if (!opts) {
        coding_compact_options_init(&def_opts);
        opts = &def_opts;
    }
    if (!msgs_pptr || !*msgs_pptr || !mc_ptr) {
        if (out_res) {
            init_result(out_res, opts->trigger, 0, 0);
        }
        return -1;
    }

    csilk_ai_message_t*     msgs = *msgs_pptr;
    size_t                  n = *mc_ptr;
    size_t                  tok_before = coding_compact_estimate_ai_messages_tokens(msgs, n);
    coding_compact_result_t local_res;
    init_result(&local_res, opts->trigger, n, tok_before);

    size_t sys_end = 0;
    while (sys_end < n && msgs[sys_end].role && strcmp(msgs[sys_end].role, "system") == 0) {
        sys_end++;
    }

    size_t summarize_end = compute_split_end_generic(
        n, sys_end, tok_before, opts, ai_is_tool_cb, ai_has_tcs_cb, ai_tok_cb, msgs);
    if (summarize_end <= sys_end) {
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

    coding_compact_touched_files_t tf;
    coding_compact_collect_touched_files_ai(&tf, msgs, sys_end, summarize_end, opts->modified_files_summary);

    char*                     final_summary = NULL;
    coding_compact_strategy_t strategy = CODING_COMPACT_STRATEGY_HEURISTIC;
    if (opts->allow_llm) {
        char* transcript = coding_compact_build_transcript_ai(msgs, sys_end, summarize_end, opts, &tf);
        if (transcript) {
            final_summary = coding_compact_run_llm_summary(transcript, opts);
            free(transcript);
            if (final_summary) {
                strategy = CODING_COMPACT_STRATEGY_LLM;
            }
        }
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
        free_ai_message_contents(&msgs[i]);
    }
    size_t dst_tail = sys_end + 1 + (need_bridge ? 1 : 0);
    if (tail_count > 0 && dst_tail != summarize_end) {
        memmove(&msgs[dst_tail],
                &msgs[summarize_end],
                tail_count * sizeof(csilk_ai_message_t));
    }
    msgs[sys_end] = (csilk_ai_message_t){
        .role = compact_role_literal("user"),
        .content = summary_for_msg,
        .tool_call_id = NULL,
        .tool_calls = NULL,
        .tool_call_count = 0,
    };
    if (need_bridge) {
        msgs[sys_end + 1] = (csilk_ai_message_t){
            .role = compact_role_literal("assistant"),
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

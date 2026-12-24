#include "services/ai/coding/compact/coding_compact_priv.h"

#include <stdlib.h>
#include <string.h>

bool
coding_compact_json_msg_is_role(const csilk_json_t* m, const char* role)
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
        } else if (trigger == CODING_COMPACT_TRIGGER_MANUAL && non_sys >= 3) {
            keep_min = 2;
        } else {
            return sys_end; /* no-op */
        }
    }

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

    size_t hard_min = (trigger == CODING_COMPACT_TRIGGER_OVERFLOW) ? 1 : 2;
    while (kept_msgs > hard_min && kept_tok > keep_budget * 2 && split < n) {
        kept_tok -= tok_fn(ctx, split);
        split++;
        kept_msgs--;
    }

    while (split < n && is_tool_fn(ctx, split)) {
        split++;
    }
    if (split >= n) {
        split = n;
        while (split > sys_end && is_tool_fn(ctx, split - 1)) {
            split--;
        }
        if (split > sys_end && has_tcs_fn(ctx, split - 1)) {
            split--;
        }
    }
    if (split > sys_end && has_tcs_fn(ctx, split - 1) && split < n && is_tool_fn(ctx, split)) {
        while (split < n && is_tool_fn(ctx, split)) {
            split++;
        }
    }
    if (split <= sys_end) {
        return sys_end;
    }
    return split;
}

static bool
json_is_tool_cb(const void* ctx, size_t idx)
{
    return coding_compact_json_msg_is_role(csilk_json_array_get((const csilk_json_t*)ctx, idx),
                                           "tool");
}

static bool
json_has_tcs_cb(const void* ctx, size_t idx)
{
    return json_msg_has_tool_calls(csilk_json_array_get((const csilk_json_t*)ctx, idx));
}

static size_t
json_tok_cb(const void* ctx, size_t idx)
{
    return coding_compact_estimate_json_msg_tokens(
        csilk_json_array_get((const csilk_json_t*)ctx, idx));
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

size_t
coding_compact_compute_split_json(const csilk_json_t*             old,
                                  size_t                          n,
                                  size_t                          sys_end,
                                  size_t                          tokens_before,
                                  const coding_compact_options_t* opts)
{
    return compute_split_end_generic(
        n, sys_end, tokens_before, opts, json_is_tool_cb, json_has_tcs_cb, json_tok_cb, old);
}

size_t
coding_compact_compute_split_ai(const csilk_ai_message_t*       msgs,
                                size_t                          n,
                                size_t                          sys_end,
                                size_t                          tokens_before,
                                const coding_compact_options_t* opts)
{
    return compute_split_end_generic(
        n, sys_end, tokens_before, opts, ai_is_tool_cb, ai_has_tcs_cb, ai_tok_cb, msgs);
}

void
coding_compact_free_ai_message_contents(csilk_ai_message_t* m)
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

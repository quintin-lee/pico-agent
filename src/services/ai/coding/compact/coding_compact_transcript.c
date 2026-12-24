#include "services/ai/coding/compact/coding_compact_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* Shared context / plan / transcript builders (recency-preserving)           */
/* -------------------------------------------------------------------------- */

static void
append_clamped_message_text(coding_compact_buf_t* buf, const char* content, size_t per_msg_cap)
{
    if (!content || !content[0]) {
        return;
    }
    size_t len = strlen(content);
    if (len <= per_msg_cap) {
        coding_compact_buf_append_n(buf, content, len);
        return;
    }
    size_t head_len = coding_compact_utf8_safe_prefix_len(content, (per_msg_cap * 3) / 4);
    size_t tail_budget = per_msg_cap / 5;
    size_t tail_off = coding_compact_utf8_safe_suffix_offset(content, len, tail_budget);
    if (tail_off <= head_len) {
        coding_compact_buf_append_n(
            buf, content, coding_compact_utf8_safe_prefix_len(content, per_msg_cap));
        coding_compact_buf_append(buf, " ...(truncated)");
        return;
    }
    coding_compact_buf_append_n(buf, content, head_len);
    char marker[96];
    snprintf(marker, sizeof(marker), "\n... [%zu bytes omitted] ...\n", tail_off - head_len);
    coding_compact_buf_append(buf, marker);
    coding_compact_buf_append_n(buf, content + tail_off, len - tail_off);
}

void
coding_compact_append_plan_digest(coding_compact_buf_t* sb, const char* active_plan_json)
{
    if (!active_plan_json || !active_plan_json[0]) {
        return;
    }
    csilk_json_t* parsed = csilk_json_parse(active_plan_json);
    if (!parsed || !csilk_json_is_object(parsed)) {
        csilk_json_free(parsed);
        return;
    }
    const csilk_json_t* steps = csilk_json_get_array(parsed, "plan");
    if (steps && csilk_json_is_array(steps) && csilk_json_array_size(steps) > 0) {
        coding_compact_buf_append(sb, "\n### Active Plan\n");
        size_t sn = csilk_json_array_size(steps);
        for (size_t i = 0; i < sn && i < 16; i++) {
            const csilk_json_t* it = csilk_json_array_get(steps, i);
            const char*         step = it ? csilk_json_get_string(it, "step") : NULL;
            const char*         st = it ? csilk_json_get_string(it, "status") : NULL;
            if (!step || !step[0]) {
                continue;
            }
            const char* mark = (st && strcmp(st, "completed") == 0)
                                   ? "[x]"
                                   : ((st && strcmp(st, "in_progress") == 0) ? "[>]" : "[ ]");
            coding_compact_buf_append(sb, "- ");
            coding_compact_buf_append(sb, mark);
            coding_compact_buf_append(sb, " ");
            coding_compact_buf_append(sb, step);
            coding_compact_buf_append(sb, "\n");
        }
    }
    csilk_json_free(parsed);
}

static void
append_prompt_context_blocks(coding_compact_buf_t*                 prompt,
                             const coding_compact_options_t*       opts,
                             const coding_compact_touched_files_t* tf,
                             bool                                  has_prior_summary)
{
    if (has_prior_summary) {
        coding_compact_buf_append(
            prompt,
            "Note: The transcript starts with a previous compacted summary. "
            "Preserve and merge all still-relevant facts, decisions, files, and open items "
            "from that prior summary into the new unified summary.\n\n");
    }
    if (opts && opts->focus && opts->focus[0]) {
        coding_compact_buf_append(prompt, "Focus especially on: ");
        coding_compact_buf_append(prompt, opts->focus);
        coding_compact_buf_append(prompt, "\n\n");
    }
    if (opts && opts->active_plan_json && opts->active_plan_json[0]) {
        coding_compact_buf_append(prompt, "Active Plan JSON (preserve pending/in_progress items):\n");
        append_clamped_message_text(prompt, opts->active_plan_json, 2048);
        coding_compact_buf_append(prompt, "\n\n");
    }
    if (tf && tf->count > 0) {
        coding_compact_buf_append(prompt, "Files Referenced/Modified:\n");
        for (size_t i = 0; i < tf->count; i++) {
            coding_compact_buf_append(prompt, "- ");
            coding_compact_buf_append(prompt, tf->paths[i]);
            if (tf->modified[i]) {
                coding_compact_buf_append(prompt, " (modified)");
            }
            coding_compact_buf_append(prompt, "\n");
        }
        coding_compact_buf_append(prompt, "\n");
    }
}

static size_t
transcript_budget_bytes(const coding_compact_options_t* opts)
{
    int    ctx_win = coding_compact_resolve_context_window_for_model(
        opts ? opts->context_window : 0, opts ? opts->model : NULL);
    size_t max_cap = (ctx_win >= 200000) ? 160000 : 120000;
    size_t cap = (size_t)ctx_win * 2;
    if (cap < 12000) {
        cap = 12000;
    }
    if (cap > max_cap) {
        cap = max_cap;
    }
    return cap;
}

static size_t
compute_per_msg_cap(const char* role, size_t base_cap, size_t rem_bytes)
{
    size_t cap = base_cap;
    if (role && strcmp(role, "tool") == 0 && cap > 2000) {
        cap = 2000;
    }
    if (cap > rem_bytes) {
        cap = rem_bytes;
    }
    return cap;
}

static void
append_json_transcript_msg(coding_compact_buf_t* tr,
                           const csilk_json_t*   m,
                           size_t                max_bytes,
                           size_t                base_cap)
{
    if (!m || tr->len + 128 >= max_bytes) {
        return;
    }
    const char* role = csilk_json_get_string(m, "role");
    const char* content = csilk_json_get_string(m, "content");
    const char* tcid = csilk_json_get_string(m, "tool_call_id");
    coding_compact_buf_append(tr, "[");
    coding_compact_buf_append(tr, role ? role : "msg");
    if (tcid && tcid[0]) {
        coding_compact_buf_append(tr, " ");
        coding_compact_buf_append(tr, tcid);
    }
    coding_compact_buf_append(tr, "]: ");
    size_t rem = max_bytes > tr->len ? (max_bytes - tr->len) : 0;
    size_t per_msg = compute_per_msg_cap(role, base_cap, rem);
    if (content && content[0] && per_msg > 32) {
        append_clamped_message_text(tr, content, per_msg);
    }
    const csilk_json_t* tcs = csilk_json_get_array(m, "tool_calls");
    if (tcs && csilk_json_is_array(tcs) && csilk_json_array_size(tcs) > 0 && tr->len + 64 < max_bytes) {
        coding_compact_buf_append(tr, " [tool_calls: ");
        size_t tn = csilk_json_array_size(tcs);
        for (size_t j = 0; j < tn && tr->len + 64 < max_bytes; j++) {
            const csilk_json_t* tc = csilk_json_array_get(tcs, j);
            const char*         nm = tc ? csilk_json_get_string(tc, "name") : NULL;
            const char*         args = tc ? csilk_json_get_string(tc, "arguments") : NULL;
            if (tc) {
                const csilk_json_t* fn = csilk_json_get_object(tc, "function");
                if (fn) {
                    if (!nm) {
                        nm = csilk_json_get_string(fn, "name");
                    }
                    if (!args) {
                        args = csilk_json_get_string(fn, "arguments");
                    }
                }
            }
            if (j > 0) {
                coding_compact_buf_append(tr, "; ");
            }
            coding_compact_buf_append(tr, nm ? nm : "tool");
            if (args && args[0]) {
                char asnip[160];
                coding_compact_sanitize_snippet(args, 140, asnip, sizeof(asnip));
                coding_compact_buf_append(tr, "(");
                coding_compact_buf_append(tr, asnip);
                coding_compact_buf_append(tr, ")");
            }
        }
        coding_compact_buf_append(tr, "]");
    }
    coding_compact_buf_append(tr, "\n");
}

static void
append_ai_transcript_msg(coding_compact_buf_t*     tr,
                         const csilk_ai_message_t* m,
                         size_t                    max_bytes,
                         size_t                    base_cap)
{
    if (!m || tr->len + 128 >= max_bytes) {
        return;
    }
    const char* role = m->role ? m->role : "msg";
    coding_compact_buf_append(tr, "[");
    coding_compact_buf_append(tr, role);
    if (m->tool_call_id && m->tool_call_id[0]) {
        coding_compact_buf_append(tr, " ");
        coding_compact_buf_append(tr, m->tool_call_id);
    }
    coding_compact_buf_append(tr, "]: ");
    size_t rem = max_bytes > tr->len ? (max_bytes - tr->len) : 0;
    size_t per_msg = compute_per_msg_cap(role, base_cap, rem);
    if (m->content && m->content[0] && per_msg > 32) {
        append_clamped_message_text(tr, m->content, per_msg);
    }
    if (m->tool_calls && m->tool_call_count > 0 && tr->len + 64 < max_bytes) {
        coding_compact_buf_append(tr, " [tool_calls: ");
        for (size_t j = 0; j < m->tool_call_count && tr->len + 64 < max_bytes; j++) {
            if (j > 0) {
                coding_compact_buf_append(tr, "; ");
            }
            coding_compact_buf_append(tr, m->tool_calls[j].name ? m->tool_calls[j].name : "tool");
            if (m->tool_calls[j].arguments && m->tool_calls[j].arguments[0]) {
                char asnip[160];
                coding_compact_sanitize_snippet(m->tool_calls[j].arguments, 140, asnip, sizeof(asnip));
                coding_compact_buf_append(tr, "(");
                coding_compact_buf_append(tr, asnip);
                coding_compact_buf_append(tr, ")");
            }
        }
        coding_compact_buf_append(tr, "]");
    }
    coding_compact_buf_append(tr, "\n");
}

static void
append_recency_window(coding_compact_buf_t* tr,
                      const void*           ctx,
                      size_t                msg_start,
                      size_t                summarize_end,
                      size_t                max_bytes,
                      void (*emit_fn)(coding_compact_buf_t*, const void*, size_t, size_t, size_t))
{
    size_t rem_count = (summarize_end > msg_start) ? (summarize_end - msg_start) : 0;
    size_t avail = max_bytes > tr->len ? (max_bytes - tr->len) : 0;
    size_t max_fit = avail / 450;
    if (rem_count == 0) {
        return;
    }
    if (rem_count <= max_fit || rem_count <= 4) {
        size_t base_cap = avail / rem_count;
        if (base_cap < 1200) {
            base_cap = 1200;
        }
        if (base_cap > 4000) {
            base_cap = 4000;
        }
        for (size_t i = msg_start; i < summarize_end && tr->len + 128 < max_bytes; i++) {
            emit_fn(tr, ctx, i, max_bytes, base_cap);
        }
        return;
    }
    size_t anchors = 2;
    size_t tail_fit = (max_fit > anchors + 1) ? (max_fit - anchors - 1) : 2;
    if (tail_fit >= rem_count - anchors) {
        tail_fit = rem_count - anchors;
    }
    size_t tail_start = summarize_end - tail_fit;
    size_t omitted = (tail_start > msg_start + anchors) ? (tail_start - (msg_start + anchors)) : 0;
    size_t base_cap = avail / (anchors + tail_fit);
    if (base_cap < 800) {
        base_cap = 800;
    }
    if (base_cap > 3200) {
        base_cap = 3200;
    }
    for (size_t i = msg_start; i < msg_start + anchors && i < summarize_end; i++) {
        emit_fn(tr, ctx, i, max_bytes, base_cap);
    }
    if (omitted > 0) {
        char mark[112];
        snprintf(mark,
                 sizeof(mark),
                 "\n... [%zu earlier messages omitted to preserve recent context] ...\n",
                 omitted);
        coding_compact_buf_append(tr, mark);
    }
    for (size_t i = tail_start; i < summarize_end && tr->len + 128 < max_bytes; i++) {
        emit_fn(tr, ctx, i, max_bytes, base_cap);
    }
}

static void
emit_json_tr_cb(coding_compact_buf_t* tr, const void* ctx, size_t idx, size_t max_bytes, size_t base_cap)
{
    append_json_transcript_msg(tr, csilk_json_array_get((const csilk_json_t*)ctx, idx), max_bytes, base_cap);
}

static void
emit_ai_tr_cb(coding_compact_buf_t* tr, const void* ctx, size_t idx, size_t max_bytes, size_t base_cap)
{
    const csilk_ai_message_t* msgs = (const csilk_ai_message_t*)ctx;
    append_ai_transcript_msg(tr, &msgs[idx], max_bytes, base_cap);
}

char*
coding_compact_build_transcript_json(const csilk_json_t*                   old,
                                     size_t                                sys_end,
                                     size_t                                summarize_end,
                                     const coding_compact_options_t*       opts,
                                     const coding_compact_touched_files_t* tf)
{
    const size_t        max_bytes = transcript_budget_bytes(opts);
    const csilk_json_t* first = csilk_json_array_get(old, sys_end);
    bool has_prior = (first && (csilk_json_get_object(first, "pico_compact") != NULL ||
                                coding_compact_is_summary_text(csilk_json_get_string(first, "content"))));

    coding_compact_buf_t tr = {0};
    coding_compact_buf_append(&tr, "Summarize the following software engineering conversation transcript.\n\n");
    append_prompt_context_blocks(&tr, opts, tf, has_prior);
    coding_compact_buf_append(&tr, "Transcript:\n");

    size_t msg_start = sys_end;
    if (has_prior && msg_start < summarize_end) {
        size_t avail = max_bytes > tr.len ? (max_bytes - tr.len) : 0;
        size_t pcap = (avail / 3 < 16384) ? (avail / 3) : 16384;
        if (pcap < 2048) {
            pcap = 2048;
        }
        append_json_transcript_msg(&tr, first, max_bytes, pcap);
        msg_start++;
    }
    if (msg_start < summarize_end) {
        const csilk_json_t* nxt = csilk_json_array_get(old, msg_start);
        if (nxt && coding_compact_is_bridge_text(csilk_json_get_string(nxt, "content"))) {
            msg_start++;
        }
    }
    append_recency_window(&tr, old, msg_start, summarize_end, max_bytes, emit_json_tr_cb);
    return tr.data;
}

char*
coding_compact_build_transcript_ai(const csilk_ai_message_t*             msgs,
                                   size_t                                sys_end,
                                   size_t                                summarize_end,
                                   const coding_compact_options_t*       opts,
                                   const coding_compact_touched_files_t* tf)
{
    const size_t max_bytes = transcript_budget_bytes(opts);
    bool         has_prior = (sys_end < summarize_end) &&
                     coding_compact_is_summary_text(msgs[sys_end].content);

    coding_compact_buf_t tr = {0};
    coding_compact_buf_append(&tr, "Summarize the following software engineering conversation transcript.\n\n");
    append_prompt_context_blocks(&tr, opts, tf, has_prior);
    coding_compact_buf_append(&tr, "Transcript:\n");

    size_t msg_start = sys_end;
    if (has_prior && msg_start < summarize_end) {
        size_t avail = max_bytes > tr.len ? (max_bytes - tr.len) : 0;
        size_t pcap = (avail / 3 < 16384) ? (avail / 3) : 16384;
        if (pcap < 2048) {
            pcap = 2048;
        }
        append_ai_transcript_msg(&tr, &msgs[msg_start], max_bytes, pcap);
        msg_start++;
    }
    if (msg_start < summarize_end && coding_compact_is_bridge_text(msgs[msg_start].content)) {
        msg_start++;
    }
    append_recency_window(&tr, msgs, msg_start, summarize_end, max_bytes, emit_ai_tr_cb);
    return tr.data;
}

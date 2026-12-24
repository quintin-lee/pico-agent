#include "services/ai/coding/compact/coding_compact_priv.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* LLM summarizer                                                             */
/* -------------------------------------------------------------------------- */

static char*
extract_xml_summary_block(const char* raw)
{
    if (!raw || !raw[0]) {
        return NULL;
    }
    const char* s_open = strstr(raw, "<summary>");
    if (s_open) {
        s_open += 9;
        while (*s_open == '\n' || *s_open == '\r' || *s_open == ' ' || *s_open == '\t') {
            s_open++;
        }
        const char* s_close = strstr(s_open, "</summary>");
        size_t      len = s_close ? (size_t)(s_close - s_open) : strlen(s_open);
        while (len > 0 && (s_open[len - 1] == '\n' || s_open[len - 1] == '\r' ||
                           s_open[len - 1] == ' ' || s_open[len - 1] == '\t')) {
            len--;
        }
        if (len > 0) {
            char* out = (char*)malloc(len + 1);
            if (out) {
                memcpy(out, s_open, len);
                out[len] = '\0';
                return out;
            }
        }
    }

    const char* a_close = strstr(raw, "</analysis>");
    const char* start = a_close ? (a_close + 11) : raw;
    while (*start == '\n' || *start == '\r' || *start == ' ' || *start == '\t') {
        start++;
    }
    size_t len = strlen(start);
    while (len > 0 && (start[len - 1] == '\n' || start[len - 1] == '\r' ||
                       start[len - 1] == ' ' || start[len - 1] == '\t')) {
        len--;
    }
    if (len == 0) {
        return NULL;
    }
    char* out = (char*)malloc(len + 1);
    if (out) {
        memcpy(out, start, len);
        out[len] = '\0';
    }
    return out;
}

char*
coding_compact_run_llm_summary(const char*                     transcript,
                               const coding_compact_options_t* opts)
{
    if (!transcript || !transcript[0]) {
        return NULL;
    }
    if (opts && opts->cancel_token && *(opts->cancel_token)) {
        return NULL;
    }

    static const char* k_sys =
        "You are a precise software engineering context compactor. "
        "Condense the provided conversation transcript into a factual, dense, self-contained handoff summary "
        "so work can continue seamlessly without losing requirements, constraints, file changes, or errors.\n"
        "Output the summary inside <summary>...</summary> tags using these exact Markdown sections:\n"
        "## Primary Request & User Intent\n"
        "## Key Decisions & Constraints\n"
        "## Files & Code Changes\n"
        "## Errors, Fixes & Verification\n"
        "## Active Plan & Pending Tasks\n"
        "## Current State & Next Step\n"
        "Rules:\n"
        "- Do not invent facts. Keep exact file paths, symbol/function names, commands, and error messages.\n"
        "- Clearly distinguish verified/completed changes from unverified or pending work.\n"
        "- Preserve explicit user constraints and preferences, and merge/deduplicate any prior summary.\n"
        "- Be concise and dense; avoid narrative filler and large verbatim code dumps.";

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    rctx.user_id = 1;
    rctx.disable_tools = true;
    rctx.disable_stream = true;
    rctx.has_max_retries = true;
    rctx.max_retries = 1;
    rctx.enable_coding_tools = false;
    rctx.limits.max_iterations = 1;
    rctx.max_tokens = 4096;
    rctx.temperature = 0.2;
    rctx.has_enable_thinking = true;
    rctx.enable_thinking = false;
    snprintf(rctx.reasoning_effort, sizeof(rctx.reasoning_effort), "low");
    rctx.cancel_token = opts ? opts->cancel_token : NULL;
    if (opts && opts->provider && opts->provider[0]) {
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "%s", opts->provider);
    }
    if (opts && opts->model && opts->model[0]) {
        snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", opts->model);
    }

    csilk_json_t* sys_m = csilk_json_object();
    csilk_json_add_string(sys_m, "role", "system");
    csilk_json_add_string(sys_m, "content", k_sys);
    csilk_json_array_append(rctx.messages, sys_m);

    csilk_json_t* usr_m = csilk_json_object();
    csilk_json_add_string(usr_m, "role", "user");
    csilk_json_add_string(usr_m, "content", transcript);
    csilk_json_array_append(rctx.messages, usr_m);

    ai_runtime_result_t res = ai_runtime_execute(NULL, &rctx, NULL);
    char*               final_summary = NULL;
    if (res.status.code == AI_RUNTIME_ERR_OK && res.final_content && res.final_content[0]) {
        char* body = extract_xml_summary_block(res.final_content);
        if (body && strlen(body) >= 20) {
            const char*          focus = (opts && opts->focus && opts->focus[0]) ? opts->focus : NULL;
            coding_compact_buf_t sb = {0};
            coding_compact_buf_append(&sb, "[Compacted conversation summary (LLM)");
            if (focus) {
                coding_compact_buf_append(&sb, "; focus: ");
                coding_compact_buf_append(&sb, focus);
            }
            coding_compact_buf_append(&sb, "]\n");
            coding_compact_buf_append(&sb, body);
            final_summary = sb.data;
        }
        free(body);
    }
    free(res.final_content);
    ai_runtime_context_free(&rctx);
    return final_summary;
}

/* -------------------------------------------------------------------------- */
/* Rolling-safe, recency-biased heuristic fallback                            */
/* -------------------------------------------------------------------------- */

static bool
content_looks_like_tool_error(const char* content)
{
    if (!content || !content[0]) {
        return false;
    }
    if (strstr(content, "\"ok\":false") != NULL ||
        strstr(content, "\"ok\": false") != NULL ||
        strstr(content, "\"error\":") != NULL ||
        strstr(content, "exit_code=") != NULL) {
        if (strstr(content, "exit_code=0") != NULL &&
            strstr(content, "\"ok\":false") == NULL &&
            strstr(content, "\"error\":") == NULL) {
            return false;
        }
        return true;
    }
    const char* ec = strstr(content, "\"exit_code\":");
    if (ec) {
        ec += 12;
        while (*ec == ' ' || *ec == '\t') {
            ec++;
        }
        if (*ec != '\0' && *ec != '0') {
            return true;
        }
    }
    return false;
}

static void
append_prior_summary_body(coding_compact_buf_t* sb, const char* content)
{
    if (!content || !content[0]) {
        return;
    }
    const char* body = content;
    if (coding_compact_is_summary_text(body)) {
        const char* nl = strchr(body, '\n');
        if (nl) {
            body = nl + 1;
        }
    }
    while (*body == '\n' || *body == '\r') {
        body++;
    }
    if (!body[0]) {
        return;
    }
    size_t take = coding_compact_utf8_safe_prefix_len(body, 4096);
    coding_compact_buf_append(sb, "\n### Prior Summary\n");
    coding_compact_buf_append_n(sb, body, take);
    if (strlen(body) > take) {
        coding_compact_buf_append(sb, "\n...(truncated prior summary)");
    }
    coding_compact_buf_append(sb, "\n");
}

static void
append_heuristic_header_blocks(coding_compact_buf_t*                 sb,
                               size_t                                condensed,
                               const coding_compact_options_t*       opts,
                               const coding_compact_touched_files_t* tf)
{
    const char* focus = (opts && opts->focus && opts->focus[0]) ? opts->focus : NULL;
    char        hdr[512];
    snprintf(hdr,
             sizeof(hdr),
             "[Compacted conversation summary: %zu earlier messages condensed%s%s]\n",
             condensed,
             focus ? "; focus: " : "",
             focus ? focus : "");
    coding_compact_buf_append(sb, hdr);

    if (opts && opts->active_plan_json && opts->active_plan_json[0]) {
        coding_compact_append_plan_digest(sb, opts->active_plan_json);
    }
    if (tf && tf->count > 0) {
        coding_compact_buf_append(sb, "\n### Touched Files\n");
        for (size_t i = 0; i < tf->count; i++) {
            coding_compact_buf_append(sb, "- ");
            coding_compact_buf_append(sb, tf->paths[i]);
            if (tf->modified[i]) {
                coding_compact_buf_append(sb, " (modified)");
            }
            coding_compact_buf_append(sb, "\n");
        }
    }
}

static void
append_digest_line(coding_compact_buf_t* sb,
                   const char*           role,
                   const char*           content,
                   const char*           tool_summary)
{
    if (content && content[0]) {
        if (coding_compact_is_bridge_text(content)) {
            return;
        }
        char snip[180];
        coding_compact_sanitize_snippet(content, 150, snip, sizeof(snip));
        if (snip[0]) {
            coding_compact_buf_append(sb, "- ");
            coding_compact_buf_append(sb, role ? role : "msg");
            coding_compact_buf_append(sb, ": ");
            coding_compact_buf_append(sb, snip);
            if (strlen(content) > 150) {
                coding_compact_buf_append(sb, "...");
            }
            coding_compact_buf_append(sb, "\n");
        }
    } else if (tool_summary && tool_summary[0]) {
        coding_compact_buf_append(sb, "- assistant tool_calls: ");
        coding_compact_buf_append(sb, tool_summary);
        coding_compact_buf_append(sb, "\n");
    }
}

static void
append_json_digest_item(coding_compact_buf_t* sb, const csilk_json_t* m)
{
    const char* role = m ? csilk_json_get_string(m, "role") : "msg";
    const char* content = m ? csilk_json_get_string(m, "content") : "";
    if (content && content[0]) {
        append_digest_line(sb, role, content, NULL);
        return;
    }
    const csilk_json_t* tcs = m ? csilk_json_get_array(m, "tool_calls") : NULL;
    if (tcs && csilk_json_is_array(tcs) && csilk_json_array_size(tcs) > 0) {
        char   names[256] = {0};
        size_t pos = 0;
        size_t tn = csilk_json_array_size(tcs);
        for (size_t j = 0; j < tn && j < 6 && pos + 8 < sizeof(names); j++) {
            const csilk_json_t* tc = csilk_json_array_get(tcs, j);
            const char*         nm = tc ? csilk_json_get_string(tc, "name") : NULL;
            if (!nm && tc) {
                const csilk_json_t* fn = csilk_json_get_object(tc, "function");
                nm = fn ? csilk_json_get_string(fn, "name") : NULL;
            }
            int w = snprintf(names + pos, sizeof(names) - pos, "%s%s", j > 0 ? ", " : "", nm ? nm : "tool");
            if (w > 0) {
                pos = (pos + (size_t)w < sizeof(names)) ? (pos + (size_t)w) : (sizeof(names) - 1);
            }
        }
        append_digest_line(sb, role, NULL, names);
    }
}

static void
append_ai_digest_item(coding_compact_buf_t* sb, const csilk_ai_message_t* m)
{
    const char* role = m->role ? m->role : "msg";
    if (m->content && m->content[0]) {
        append_digest_line(sb, role, m->content, NULL);
        return;
    }
    if (m->tool_calls && m->tool_call_count > 0) {
        char   names[256] = {0};
        size_t pos = 0;
        for (size_t j = 0; j < m->tool_call_count && j < 6 && pos + 8 < sizeof(names); j++) {
            const char* nm = m->tool_calls[j].name ? m->tool_calls[j].name : "tool";
            int         w = snprintf(names + pos, sizeof(names) - pos, "%s%s", j > 0 ? ", " : "", nm);
            if (w > 0) {
                pos = (pos + (size_t)w < sizeof(names)) ? (pos + (size_t)w) : (sizeof(names) - 1);
            }
        }
        append_digest_line(sb, role, NULL, names);
    }
}

char*
coding_compact_build_heuristic_summary_json(const csilk_json_t*                   old,
                                            size_t                                sys_end,
                                            size_t                                summarize_end,
                                            const coding_compact_options_t*       opts,
                                            const coding_compact_touched_files_t* tf)
{
    const size_t         k_max_bytes = 12288;
    coding_compact_buf_t sb = {0};
    append_heuristic_header_blocks(&sb, summarize_end - sys_end, opts, tf);

    size_t digest_start = sys_end;
    if (digest_start < summarize_end) {
        const csilk_json_t* first = csilk_json_array_get(old, digest_start);
        const char*         fc = first ? csilk_json_get_string(first, "content") : NULL;
        if (first && (csilk_json_get_object(first, "pico_compact") != NULL ||
                      coding_compact_is_summary_text(fc))) {
            append_prior_summary_body(&sb, fc);
            digest_start++;
        }
    }

    size_t err_idxs[4];
    size_t err_cnt = 0;
    for (size_t idx = summarize_end; idx > digest_start && err_cnt < 4; idx--) {
        const csilk_json_t* m = csilk_json_array_get(old, idx - 1);
        const char*         role = m ? csilk_json_get_string(m, "role") : NULL;
        const char*         content = m ? csilk_json_get_string(m, "content") : NULL;
        if (role && strcmp(role, "tool") == 0 && content_looks_like_tool_error(content)) {
            err_idxs[err_cnt++] = idx - 1;
        }
    }
    if (err_cnt > 0 && sb.len + 256 < k_max_bytes) {
        coding_compact_buf_append(&sb, "\n### Recent Errors / Key Signals\n");
        for (size_t e = err_cnt; e > 0 && sb.len + 220 < k_max_bytes; e--) {
            const csilk_json_t* m = csilk_json_array_get(old, err_idxs[e - 1]);
            const char*         c = m ? csilk_json_get_string(m, "content") : NULL;
            char                snip[180];
            coding_compact_sanitize_snippet(c, 150, snip, sizeof(snip));
            if (snip[0]) {
                coding_compact_buf_append(&sb, "- ");
                coding_compact_buf_append(&sb, snip);
                coding_compact_buf_append(&sb, "\n");
            }
        }
    }

    coding_compact_buf_append(&sb, "\n### Earlier Messages Digest\n");
    size_t rem_bytes = k_max_bytes > sb.len ? (k_max_bytes - sb.len) : 0;
    size_t max_items = rem_bytes / 180;
    size_t count = summarize_end > digest_start ? (summarize_end - digest_start) : 0;
    if (count <= max_items || count <= 4) {
        for (size_t i = digest_start; i < summarize_end && sb.len + 220 < k_max_bytes; i++) {
            append_json_digest_item(&sb, csilk_json_array_get(old, i));
        }
    } else {
        size_t anchors = 2;
        size_t tail_fit = max_items > anchors + 1 ? (max_items - anchors - 1) : 2;
        if (tail_fit >= count - anchors) {
            tail_fit = count - anchors;
        }
        size_t tail_start = summarize_end - tail_fit;
        size_t omitted = tail_start > (digest_start + anchors) ? (tail_start - (digest_start + anchors)) : 0;
        for (size_t i = digest_start; i < digest_start + anchors && sb.len + 220 < k_max_bytes; i++) {
            append_json_digest_item(&sb, csilk_json_array_get(old, i));
        }
        if (omitted > 0) {
            char mark[80];
            snprintf(mark, sizeof(mark), "- ... (%zu middle messages omitted) ...\n", omitted);
            coding_compact_buf_append(&sb, mark);
        }
        for (size_t i = tail_start; i < summarize_end && sb.len + 220 < k_max_bytes; i++) {
            append_json_digest_item(&sb, csilk_json_array_get(old, i));
        }
    }
    return sb.data;
}

char*
coding_compact_build_heuristic_summary_ai(const csilk_ai_message_t*             msgs,
                                          size_t                                sys_end,
                                          size_t                                summarize_end,
                                          const coding_compact_options_t*       opts,
                                          const coding_compact_touched_files_t* tf)
{
    const size_t         k_max_bytes = 12288;
    coding_compact_buf_t sb = {0};
    append_heuristic_header_blocks(&sb, summarize_end - sys_end, opts, tf);

    size_t digest_start = sys_end;
    if (digest_start < summarize_end && coding_compact_is_summary_text(msgs[digest_start].content)) {
        append_prior_summary_body(&sb, msgs[digest_start].content);
        digest_start++;
    }

    size_t err_idxs[4];
    size_t err_cnt = 0;
    for (size_t idx = summarize_end; idx > digest_start && err_cnt < 4; idx--) {
        const csilk_ai_message_t* m = &msgs[idx - 1];
        if (m->role && strcmp(m->role, "tool") == 0 && content_looks_like_tool_error(m->content)) {
            err_idxs[err_cnt++] = idx - 1;
        }
    }
    if (err_cnt > 0 && sb.len + 256 < k_max_bytes) {
        coding_compact_buf_append(&sb, "\n### Recent Errors / Key Signals\n");
        for (size_t e = err_cnt; e > 0 && sb.len + 220 < k_max_bytes; e--) {
            char snip[180];
            coding_compact_sanitize_snippet(msgs[err_idxs[e - 1]].content, 150, snip, sizeof(snip));
            if (snip[0]) {
                coding_compact_buf_append(&sb, "- ");
                coding_compact_buf_append(&sb, snip);
                coding_compact_buf_append(&sb, "\n");
            }
        }
    }

    coding_compact_buf_append(&sb, "\n### Earlier Messages Digest\n");
    size_t rem_bytes = k_max_bytes > sb.len ? (k_max_bytes - sb.len) : 0;
    size_t max_items = rem_bytes / 180;
    size_t count = summarize_end > digest_start ? (summarize_end - digest_start) : 0;
    if (count <= max_items || count <= 4) {
        for (size_t i = digest_start; i < summarize_end && sb.len + 220 < k_max_bytes; i++) {
            append_ai_digest_item(&sb, &msgs[i]);
        }
    } else {
        size_t anchors = 2;
        size_t tail_fit = max_items > anchors + 1 ? (max_items - anchors - 1) : 2;
        if (tail_fit >= count - anchors) {
            tail_fit = count - anchors;
        }
        size_t tail_start = summarize_end - tail_fit;
        size_t omitted = tail_start > (digest_start + anchors) ? (tail_start - (digest_start + anchors)) : 0;
        for (size_t i = digest_start; i < digest_start + anchors && sb.len + 220 < k_max_bytes; i++) {
            append_ai_digest_item(&sb, &msgs[i]);
        }
        if (omitted > 0) {
            char mark[80];
            snprintf(mark, sizeof(mark), "- ... (%zu middle messages omitted) ...\n", omitted);
            coding_compact_buf_append(&sb, mark);
        }
        for (size_t i = tail_start; i < summarize_end && sb.len + 220 < k_max_bytes; i++) {
            append_ai_digest_item(&sb, &msgs[i]);
        }
    }
    return sb.data;
}

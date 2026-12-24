#include "services/ai/coding/compact/coding_compact_priv.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* Touched files extraction                                                   */
/* -------------------------------------------------------------------------- */

static void
touched_files_add(coding_compact_touched_files_t* tf, const char* path)
{
    if (!tf || !path || !path[0] || tf->count >= CODING_COMPACT_MAX_TOUCHED_FILES) {
        return;
    }
    while (*path == ' ' || *path == '\t' || *path == '\n' || *path == '\r') {
        path++;
    }
    if (!path[0]) {
        return;
    }
    size_t len = strlen(path);
    while (len > 0 && (path[len - 1] == ' ' || path[len - 1] == '\t' || path[len - 1] == ',' ||
                       path[len - 1] == '\n' || path[len - 1] == '\r')) {
        len--;
    }
    if (len == 0 || len >= 256) {
        return;
    }
    char clean[256];
    memcpy(clean, path, len);
    clean[len] = '\0';
    for (size_t i = 0; i < tf->count; i++) {
        if (strcmp(tf->paths[i], clean) == 0) {
            return;
        }
    }
    snprintf(tf->paths[tf->count++], 256, "%s", clean);
}

static void
touched_files_add_list(coding_compact_touched_files_t* tf, const char* csv_or_lines)
{
    if (!tf || !csv_or_lines || !csv_or_lines[0]) {
        return;
    }
    const char* p = csv_or_lines;
    while (*p && tf->count < CODING_COMPACT_MAX_TOUCHED_FILES) {
        while (*p == ',' || *p == '\n' || *p == '\r' || *p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char* start = p;
        while (*p && *p != ',' && *p != '\n' && *p != '\r') {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len > 0 && len < 256) {
            char tmp[256];
            memcpy(tmp, start, len);
            tmp[len] = '\0';
            touched_files_add(tf, tmp);
        }
    }
}

static void
extract_files_from_tool_call(coding_compact_touched_files_t* tf, const char* name, const char* args_json)
{
    if (!tf || !name || !args_json || !args_json[0]) {
        return;
    }
    bool is_patch = (strcmp(name, "apply_patch") == 0);
    bool is_file = (strcmp(name, "read_file") == 0 || strcmp(name, "write_file") == 0 ||
                    strcmp(name, "edit_file") == 0);
    if (!is_patch && !is_file) {
        return;
    }
    csilk_json_t* obj = csilk_json_parse(args_json);
    if (obj && csilk_json_is_object(obj)) {
        const char* p = csilk_json_get_string(obj, "path");
        if (!p) {
            p = csilk_json_get_string(obj, "file_path");
        }
        if (p && p[0]) {
            touched_files_add(tf, p);
        }
        if (is_patch) {
            const char* patch = csilk_json_get_string(obj, "patch");
            if (patch) {
                const char* cur = patch;
                while ((cur = strstr(cur, "*** ")) != NULL) {
                    const char* fp = NULL;
                    if (strncmp(cur, "*** Update File: ", 17) == 0) {
                        fp = cur + 17;
                    } else if (strncmp(cur, "*** Add File: ", 14) == 0) {
                        fp = cur + 14;
                    } else if (strncmp(cur, "*** Delete File: ", 17) == 0) {
                        fp = cur + 17;
                    }
                    if (fp) {
                        const char* nl = strpbrk(fp, "\r\n");
                        size_t      flen = nl ? (size_t)(nl - fp) : strlen(fp);
                        if (flen > 0 && flen < 256) {
                            char tmp[256];
                            memcpy(tmp, fp, flen);
                            tmp[flen] = '\0';
                            touched_files_add(tf, tmp);
                        }
                    }
                    cur += 4;
                }
            }
        }
    }
    csilk_json_free(obj);
}

void
coding_compact_collect_touched_files_json(coding_compact_touched_files_t*    tf,
                           const csilk_json_t* old,
                           size_t              start,
                           size_t              end,
                           const char*         extra_summary)
{
    memset(tf, 0, sizeof(*tf));
    touched_files_add_list(tf, extra_summary);
    for (size_t i = start; i < end && tf->count < CODING_COMPACT_MAX_TOUCHED_FILES; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        const csilk_json_t* tcs = m ? csilk_json_get_array(m, "tool_calls") : NULL;
        if (!tcs || !csilk_json_is_array(tcs)) {
            continue;
        }
        size_t tn = csilk_json_array_size(tcs);
        for (size_t j = 0; j < tn && tf->count < CODING_COMPACT_MAX_TOUCHED_FILES; j++) {
            const csilk_json_t* tc = csilk_json_array_get(tcs, j);
            if (!tc) {
                continue;
            }
            const char*         name = csilk_json_get_string(tc, "name");
            const char*         args = csilk_json_get_string(tc, "arguments");
            const csilk_json_t* fn = csilk_json_get_object(tc, "function");
            if (fn) {
                if (!name) {
                    name = csilk_json_get_string(fn, "name");
                }
                if (!args) {
                    args = csilk_json_get_string(fn, "arguments");
                }
            }
            extract_files_from_tool_call(tf, name, args);
        }
    }
}

void
coding_compact_collect_touched_files_ai(coding_compact_touched_files_t*          tf,
                         const csilk_ai_message_t* msgs,
                         size_t                    start,
                         size_t                    end,
                         const char*               extra_summary)
{
    memset(tf, 0, sizeof(*tf));
    touched_files_add_list(tf, extra_summary);
    for (size_t i = start; i < end && tf->count < CODING_COMPACT_MAX_TOUCHED_FILES; i++) {
        if (!msgs[i].tool_calls) {
            continue;
        }
        for (size_t j = 0; j < msgs[i].tool_call_count && tf->count < CODING_COMPACT_MAX_TOUCHED_FILES; j++) {
            extract_files_from_tool_call(
                tf, msgs[i].tool_calls[j].name, msgs[i].tool_calls[j].arguments);
        }
    }
}


/* -------------------------------------------------------------------------- */
/* Transcript builder, LLM summarizer & structured heuristic fallback         */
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
        coding_compact_buf_append_n(buf, content, coding_compact_utf8_safe_prefix_len(content, per_msg_cap));
        coding_compact_buf_append(buf, " ...(truncated)");
        return;
    }
    coding_compact_buf_append_n(buf, content, head_len);
    char marker[96];
    snprintf(marker, sizeof(marker), "\n... [%zu bytes omitted] ...\n", tail_off - head_len);
    coding_compact_buf_append(buf, marker);
    coding_compact_buf_append_n(buf, content + tail_off, len - tail_off);
}

static void
append_prompt_context_blocks(coding_compact_buf_t*                         prompt,
                             const coding_compact_options_t* opts,
                             const coding_compact_touched_files_t*          tf,
                             bool                            has_prior_summary)
{
    if (has_prior_summary) {
        coding_compact_buf_append(prompt,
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
            coding_compact_buf_append(prompt, "\n");
        }
        coding_compact_buf_append(prompt, "\n");
    }
}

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

    /* Fallback: strip <analysis>...</analysis> block if present */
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
        "Condense the provided conversation transcript into a factual, self-contained handoff summary "
        "so work can continue seamlessly without losing requirements, constraints, file changes, or errors.\n"
        "Output the summary inside <summary>...</summary> tags using these exact Markdown sections:\n"
        "## Primary Request & User Intent\n"
        "## Key Decisions & Constraints\n"
        "## Files & Code Changes\n"
        "## Errors, Fixes & Verification\n"
        "## Active Plan & Pending Tasks\n"
        "## Current State & Next Step\n"
        "Do not invent facts. Keep exact file paths, function names, commands, and error messages.";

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
        if (body && body[0]) {
            const char* focus = (opts && opts->focus && opts->focus[0]) ? opts->focus : NULL;
            coding_compact_buf_t      sb = {0};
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

static void
append_plan_digest(coding_compact_buf_t* sb, const char* active_plan_json)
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

char*
coding_compact_build_heuristic_summary_json(const csilk_json_t*             old,
                             size_t                          sys_end,
                             size_t                          summarize_end,
                             const coding_compact_options_t* opts,
                             const coding_compact_touched_files_t*          tf)
{
    const size_t k_max_bytes = 12288;
    size_t       condensed = summarize_end - sys_end;
    const char*  focus = (opts && opts->focus && opts->focus[0]) ? opts->focus : NULL;

    coding_compact_buf_t sb = {0};
    char   hdr[512];
    snprintf(hdr,
             sizeof(hdr),
             "[Compacted conversation summary: %zu earlier messages condensed%s%s]\n",
             condensed,
             focus ? "; focus: " : "",
             focus ? focus : "");
    coding_compact_buf_append(&sb, hdr);

    if (opts && opts->active_plan_json && opts->active_plan_json[0]) {
        append_plan_digest(&sb, opts->active_plan_json);
    }
    if (tf && tf->count > 0) {
        coding_compact_buf_append(&sb, "\n### Touched Files\n");
        for (size_t i = 0; i < tf->count; i++) {
            coding_compact_buf_append(&sb, "- ");
            coding_compact_buf_append(&sb, tf->paths[i]);
            coding_compact_buf_append(&sb, "\n");
        }
    }
    coding_compact_buf_append(&sb, "\n### Earlier Messages Digest\n");
    for (size_t i = sys_end; i < summarize_end && sb.len + 220 < k_max_bytes; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        const char*         role = m ? csilk_json_get_string(m, "role") : "msg";
        const char*         content = m ? csilk_json_get_string(m, "content") : "";
        if (content && content[0]) {
            char snip[180];
            coding_compact_sanitize_snippet(content, 150, snip, sizeof(snip));
            if (snip[0]) {
                coding_compact_buf_append(&sb, "- ");
                coding_compact_buf_append(&sb, role ? role : "msg");
                coding_compact_buf_append(&sb, ": ");
                coding_compact_buf_append(&sb, snip);
                if (strlen(content) > 150) {
                    coding_compact_buf_append(&sb, "...");
                }
                coding_compact_buf_append(&sb, "\n");
            }
        } else if (m) {
            const csilk_json_t* tcs = csilk_json_get_array(m, "tool_calls");
            if (tcs && csilk_json_is_array(tcs) && csilk_json_array_size(tcs) > 0) {
                coding_compact_buf_append(&sb, "- assistant tool_calls: ");
                size_t tn = csilk_json_array_size(tcs);
                for (size_t j = 0; j < tn && j < 6; j++) {
                    const csilk_json_t* tc = csilk_json_array_get(tcs, j);
                    const char*         nm = tc ? csilk_json_get_string(tc, "name") : NULL;
                    if (!nm && tc) {
                        const csilk_json_t* fn = csilk_json_get_object(tc, "function");
                        nm = fn ? csilk_json_get_string(fn, "name") : NULL;
                    }
                    if (j > 0) {
                        coding_compact_buf_append(&sb, ", ");
                    }
                    coding_compact_buf_append(&sb, nm ? nm : "tool");
                }
                coding_compact_buf_append(&sb, "\n");
            }
        }
    }
    return sb.data;
}

char*
coding_compact_build_heuristic_summary_ai(const csilk_ai_message_t*       msgs,
                           size_t                          sys_end,
                           size_t                          summarize_end,
                           const coding_compact_options_t* opts,
                           const coding_compact_touched_files_t*          tf)
{
    const size_t k_max_bytes = 12288;
    size_t       condensed = summarize_end - sys_end;
    const char*  focus = (opts && opts->focus && opts->focus[0]) ? opts->focus : NULL;

    coding_compact_buf_t sb = {0};
    char   hdr[512];
    snprintf(hdr,
             sizeof(hdr),
             "[Compacted conversation summary: %zu earlier messages condensed%s%s]\n",
             condensed,
             focus ? "; focus: " : "",
             focus ? focus : "");
    coding_compact_buf_append(&sb, hdr);

    if (opts && opts->active_plan_json && opts->active_plan_json[0]) {
        append_plan_digest(&sb, opts->active_plan_json);
    }
    if (tf && tf->count > 0) {
        coding_compact_buf_append(&sb, "\n### Touched Files\n");
        for (size_t i = 0; i < tf->count; i++) {
            coding_compact_buf_append(&sb, "- ");
            coding_compact_buf_append(&sb, tf->paths[i]);
            coding_compact_buf_append(&sb, "\n");
        }
    }
    coding_compact_buf_append(&sb, "\n### Earlier Messages Digest\n");
    for (size_t i = sys_end; i < summarize_end && sb.len + 220 < k_max_bytes; i++) {
        const char* role = msgs[i].role ? msgs[i].role : "msg";
        if (msgs[i].content && msgs[i].content[0]) {
            char snip[180];
            coding_compact_sanitize_snippet(msgs[i].content, 150, snip, sizeof(snip));
            if (snip[0]) {
                coding_compact_buf_append(&sb, "- ");
                coding_compact_buf_append(&sb, role);
                coding_compact_buf_append(&sb, ": ");
                coding_compact_buf_append(&sb, snip);
                if (strlen(msgs[i].content) > 150) {
                    coding_compact_buf_append(&sb, "...");
                }
                coding_compact_buf_append(&sb, "\n");
            }
        } else if (msgs[i].tool_calls && msgs[i].tool_call_count > 0) {
            coding_compact_buf_append(&sb, "- assistant tool_calls: ");
            for (size_t j = 0; j < msgs[i].tool_call_count && j < 6; j++) {
                if (j > 0) {
                    coding_compact_buf_append(&sb, ", ");
                }
                coding_compact_buf_append(&sb, msgs[i].tool_calls[j].name ? msgs[i].tool_calls[j].name : "tool");
            }
            coding_compact_buf_append(&sb, "\n");
        }
    }
    return sb.data;
}

static size_t
transcript_budget_bytes(const coding_compact_options_t* opts)
{
    int    ctx_win = coding_compact_resolve_context_window(opts ? opts->context_window : 0);
    size_t cap = (size_t)ctx_win * 2;
    if (cap < 12000) {
        cap = 12000;
    }
    if (cap > 120000) {
        cap = 120000;
    }
    return cap;
}

char*
coding_compact_build_transcript_json(const csilk_json_t*             old,
                      size_t                          sys_end,
                      size_t                          summarize_end,
                      const coding_compact_options_t* opts,
                      const coding_compact_touched_files_t*          tf)
{
    const size_t max_bytes = transcript_budget_bytes(opts);
    const csilk_json_t* first = csilk_json_array_get(old, sys_end);
    bool has_prior = (first && (csilk_json_get_object(first, "pico_compact") != NULL ||
                                coding_compact_is_summary_text(csilk_json_get_string(first, "content"))));

    coding_compact_buf_t tr = {0};
    coding_compact_buf_append(&tr, "Summarize the following software engineering conversation transcript.\n\n");
    append_prompt_context_blocks(&tr, opts, tf, has_prior);
    coding_compact_buf_append(&tr, "Transcript:\n");

    for (size_t i = sys_end; i < summarize_end && tr.len + 128 < max_bytes; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        if (!m) {
            continue;
        }
        const char* role = csilk_json_get_string(m, "role");
        const char* content = csilk_json_get_string(m, "content");
        const char* tcid = csilk_json_get_string(m, "tool_call_id");
        coding_compact_buf_append(&tr, "[");
        coding_compact_buf_append(&tr, role ? role : "msg");
        if (tcid && tcid[0]) {
            coding_compact_buf_append(&tr, " ");
            coding_compact_buf_append(&tr, tcid);
        }
        coding_compact_buf_append(&tr, "]: ");
        size_t rem = max_bytes > tr.len ? (max_bytes - tr.len) : 0;
        size_t per_msg = rem < 4000 ? rem : 4000;
        if (content && content[0] && per_msg > 32) {
            append_clamped_message_text(&tr, content, per_msg);
        }
        const csilk_json_t* tcs = csilk_json_get_array(m, "tool_calls");
        if (tcs && csilk_json_is_array(tcs) && csilk_json_array_size(tcs) > 0 && tr.len + 64 < max_bytes) {
            coding_compact_buf_append(&tr, " [tool_calls: ");
            size_t tn = csilk_json_array_size(tcs);
            for (size_t j = 0; j < tn && tr.len + 64 < max_bytes; j++) {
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
                    coding_compact_buf_append(&tr, "; ");
                }
                coding_compact_buf_append(&tr, nm ? nm : "tool");
                if (args && args[0]) {
                    char asnip[160];
                    coding_compact_sanitize_snippet(args, 140, asnip, sizeof(asnip));
                    coding_compact_buf_append(&tr, "(");
                    coding_compact_buf_append(&tr, asnip);
                    coding_compact_buf_append(&tr, ")");
                }
            }
            coding_compact_buf_append(&tr, "]");
        }
        coding_compact_buf_append(&tr, "\n");
    }
    return tr.data;
}

char*
coding_compact_build_transcript_ai(const csilk_ai_message_t*       msgs,
                    size_t                          sys_end,
                    size_t                          summarize_end,
                    const coding_compact_options_t* opts,
                    const coding_compact_touched_files_t*          tf)
{
    const size_t max_bytes = transcript_budget_bytes(opts);
    bool         has_prior = coding_compact_is_summary_text(msgs[sys_end].content);

    coding_compact_buf_t tr = {0};
    coding_compact_buf_append(&tr, "Summarize the following software engineering conversation transcript.\n\n");
    append_prompt_context_blocks(&tr, opts, tf, has_prior);
    coding_compact_buf_append(&tr, "Transcript:\n");

    for (size_t i = sys_end; i < summarize_end && tr.len + 128 < max_bytes; i++) {
        const char* role = msgs[i].role ? msgs[i].role : "msg";
        coding_compact_buf_append(&tr, "[");
        coding_compact_buf_append(&tr, role);
        if (msgs[i].tool_call_id && msgs[i].tool_call_id[0]) {
            coding_compact_buf_append(&tr, " ");
            coding_compact_buf_append(&tr, msgs[i].tool_call_id);
        }
        coding_compact_buf_append(&tr, "]: ");
        size_t rem = max_bytes > tr.len ? (max_bytes - tr.len) : 0;
        size_t per_msg = rem < 4000 ? rem : 4000;
        if (msgs[i].content && msgs[i].content[0] && per_msg > 32) {
            append_clamped_message_text(&tr, msgs[i].content, per_msg);
        }
        if (msgs[i].tool_calls && msgs[i].tool_call_count > 0 && tr.len + 64 < max_bytes) {
            coding_compact_buf_append(&tr, " [tool_calls: ");
            for (size_t j = 0; j < msgs[i].tool_call_count && tr.len + 64 < max_bytes; j++) {
                if (j > 0) {
                    coding_compact_buf_append(&tr, "; ");
                }
                coding_compact_buf_append(&tr, msgs[i].tool_calls[j].name ? msgs[i].tool_calls[j].name : "tool");
                if (msgs[i].tool_calls[j].arguments && msgs[i].tool_calls[j].arguments[0]) {
                    char asnip[160];
                    coding_compact_sanitize_snippet(msgs[i].tool_calls[j].arguments, 140, asnip, sizeof(asnip));
                    coding_compact_buf_append(&tr, "(");
                    coding_compact_buf_append(&tr, asnip);
                    coding_compact_buf_append(&tr, ")");
                }
            }
            coding_compact_buf_append(&tr, "]");
        }
        coding_compact_buf_append(&tr, "\n");
    }
    return tr.data;
}


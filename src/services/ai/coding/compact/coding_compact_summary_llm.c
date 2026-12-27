/**
 * @file coding_compact_summary_llm.c
 * @brief LLM-backed compaction summary with a quality gate (core sections +
 *        one corrective retry) and heuristic fallback handled by the caller.
 */
#include "services/ai/coding/compact/coding_compact_priv.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SUMMARY_SYS_PROMPT                                                                        \
    "Condense the transcript into a dense, factual handoff inside <summary>...</summary> with "    \
    "exact headings:\n"                                                                            \
    "## Primary Request & User Intent\n"                                                           \
    "## Key Decisions & Constraints\n"                                                             \
    "## Files & Code Changes\n"                                                                    \
    "## Errors, Fixes & Verification\n"                                                            \
    "## Active Plan & Pending Tasks\n"                                                             \
    "## Current State & Next Step\n"                                                               \
    "Rules: no invented facts; keep exact paths, symbols, commands, errors; mark verified vs "     \
    "pending; preserve user constraints; merge/dedupe prior summary; no filler or large code dumps."

static const char* k_summary_nudge =
    "Your previous summary failed the quality gate. Rewrite the COMPLETE handoff inside "
    "<summary>...</summary> using all six exact '## ' headings from the system prompt, with at "
    "least three substantive sections containing concrete facts, paths, symbols, commands, errors, "
    "verified vs pending status, and the current next step. Do not emit filler, repetition, "
    "refusals, or large code dumps. Respond with only <summary>...</summary>.";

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

static bool
summary_is_acceptable(const char* body)
{
    return body && !coding_compact_summary_is_degenerate(body) &&
           coding_compact_summary_passes_quality_check(body);
}

static char*
run_summary_request(const char*                     transcript,
                    const coding_compact_options_t* opts,
                    const char*                     prior_reply,
                    const char*                     nudge)
{
    if (opts && opts->cancel_token && *(opts->cancel_token)) {
        return NULL;
    }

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
    csilk_json_add_string(sys_m, "content", SUMMARY_SYS_PROMPT);
    csilk_json_array_append(rctx.messages, sys_m);

    csilk_json_t* usr_m = csilk_json_object();
    csilk_json_add_string(usr_m, "role", "user");
    csilk_json_add_string(usr_m, "content", transcript);
    csilk_json_array_append(rctx.messages, usr_m);

    if (prior_reply && prior_reply[0]) {
        csilk_json_t* prev_m = csilk_json_object();
        csilk_json_add_string(prev_m, "role", "assistant");
        csilk_json_add_string(prev_m, "content", prior_reply);
        csilk_json_array_append(rctx.messages, prev_m);
    }
    if (nudge && nudge[0]) {
        csilk_json_t* nudge_m = csilk_json_object();
        csilk_json_add_string(nudge_m, "role", "user");
        csilk_json_add_string(nudge_m, "content", nudge);
        csilk_json_array_append(rctx.messages, nudge_m);
    }

    ai_runtime_result_t res = ai_runtime_execute(NULL, &rctx, NULL);
    char*               raw = NULL;
    if (res.status.code == AI_RUNTIME_ERR_OK && res.final_content && res.final_content[0]) {
        raw = res.final_content;
        res.final_content = NULL;
    }
    free(res.final_content);
    ai_runtime_context_free(&rctx);
    return raw;
}

static char*
format_llm_summary(const char* body, const coding_compact_options_t* opts)
{
    const char*          focus = (opts && opts->focus && opts->focus[0]) ? opts->focus : NULL;
    coding_compact_buf_t sb = {0};
    coding_compact_buf_append(&sb, "[Compacted conversation summary (LLM)");
    if (focus) {
        coding_compact_buf_append(&sb, "; focus: ");
        coding_compact_buf_append(&sb, focus);
    }
    coding_compact_buf_append(&sb, "]\n");
    coding_compact_buf_append(&sb, body);
    return sb.data;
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

    char* raw1 = run_summary_request(transcript, opts, NULL, NULL);
    char* body = raw1 ? extract_xml_summary_block(raw1) : NULL;
    bool  accepted = summary_is_acceptable(body);
    bool  nudged = false;

    if (!accepted && raw1 && raw1[0] && !(opts && opts->cancel_token && *(opts->cancel_token))) {
        nudged = true;
        char* raw2 = run_summary_request(transcript, opts, raw1, k_summary_nudge);
        free(raw1);
        raw1 = NULL;
        if (raw2 && raw2[0]) {
            char* body2 = extract_xml_summary_block(raw2);
            if (summary_is_acceptable(body2)) {
                free(body);
                body = body2;
                body2 = NULL;
                accepted = true;
            }
            free(body2);
        }
        free(raw2);
    }
    (void)nudged;
    free(raw1);

    char* result = NULL;
    if (accepted) {
        result = format_llm_summary(body, opts);
    }
    free(body);
    return result;
}

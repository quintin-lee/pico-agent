#include "services/ai/coding/hooks/coding_hooks_priv.h"

#include "csilk/csilk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


bool
coding_hooks_run_pre_tool_ex_cancel(const char*          workspace_root,
                                    const char*          tool_name,
                                    const char*          args_json,
                                    const volatile bool* cancel_token,
                                    char**               out_updated_args_json,
                                    char*                out_block_reason,
                                    size_t               reason_cap)
{
    if (out_updated_args_json) {
        *out_updated_args_json = NULL;
    }
    if (out_block_reason && reason_cap > 0) {
        out_block_reason[0] = '\0';
    }
    ai_coding_hooks_t snap;
    if (!coding_hooks_snapshot_if_enabled(&snap)) {
        return true;
    }
    if (snap.pre_tool_use_count == 0) {
        return true;
    }

    char* cur_args = strdup(args_json ? args_json : "");
    if (!cur_args) {
        return true;
    }
    bool  allowed = true;
    bool  was_updated = false;

    for (size_t i = 0; i < snap.pre_tool_use_count; i++) {
        if (cancel_token && *cancel_token) {
            allowed = false;
            if (out_block_reason && reason_cap > 0) {
                snprintf(out_block_reason, reason_cap, "Cancelled");
            }
            break;
        }
        if (!coding_hooks_matcher_matches(snap.pre_tool_matchers[i], tool_name)) {
            continue;
        }
        csilk_json_t* payload = csilk_json_object();
        csilk_json_add_string(payload, "event", "PreToolUse");
        csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
        csilk_json_add_string(payload, "tool_name", tool_name ? tool_name : "");
        csilk_json_t* parsed_args = cur_args[0] ? csilk_json_parse(cur_args) : NULL;
        if (parsed_args) {
            csilk_json_add_object(payload, "tool_input", parsed_args);
        } else {
            csilk_json_add_string(payload, "tool_input_raw", cur_args);
        }
        char* json_str = csilk_json_serialize(payload, NULL);
        csilk_json_free(payload);

        char so[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        char se[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        int  rc = coding_hooks_exec_cmd_cancel(workspace_root,
                                            snap.pre_tool_use[i],
                                            json_str,
                                            cancel_token,
                                            so,
                                            sizeof(so),
                                            se,
                                            sizeof(se));
        free(json_str);

        if (rc == 2) {
            allowed = false;
            if (out_block_reason && reason_cap > 0) {
                const char* pick = se[0] ? se : so;
                snprintf(out_block_reason,
                         reason_cap,
                         "%s",
                         pick[0] ? pick : "Blocked by PreToolUse hook (exit 2)");
            }
            break;
        }

        if (so[0] == '{') {
            bool  jblocked = false;
            char  jreason[512] = {0};
            char* updated = NULL;
            if (coding_hooks_parse_json_stdout(so, &jblocked, jreason, sizeof(jreason), &updated, NULL)) {
                if (jblocked) {
                    free(updated);
                    allowed = false;
                    if (out_block_reason && reason_cap > 0) {
                        snprintf(out_block_reason,
                                 reason_cap,
                                 "%s",
                                 jreason[0] ? jreason : "Blocked by PreToolUse hook");
                    }
                    break;
                }
                if (updated) {
                    free(cur_args);
                    cur_args = updated;
                    was_updated = true;
                }
            }
        }
    }

    if (allowed && was_updated && out_updated_args_json) {
        *out_updated_args_json = cur_args;
    } else {
        free(cur_args);
    }
    return allowed;
}

bool
coding_hooks_run_pre_tool_ex(const char* workspace_root,
                             const char* tool_name,
                             const char* args_json,
                             char**      out_updated_args_json,
                             char*       out_block_reason,
                             size_t      reason_cap)
{
    return coding_hooks_run_pre_tool_ex_cancel(
        workspace_root, tool_name, args_json, NULL, out_updated_args_json, out_block_reason, reason_cap);
}

bool
coding_hooks_run_pre_tool_cancel(const char*          workspace_root,
                                 const char*          tool_name,
                                 const char*          args_json,
                                 const volatile bool* cancel_token,
                                 char*                out_block_reason,
                                 size_t               reason_cap)
{
    return coding_hooks_run_pre_tool_ex_cancel(
        workspace_root, tool_name, args_json, cancel_token, NULL, out_block_reason, reason_cap);
}

bool
coding_hooks_run_pre_tool(const char* workspace_root,
                          const char* tool_name,
                          const char* args_json,
                          char*       out_block_reason,
                          size_t      reason_cap)
{
    return coding_hooks_run_pre_tool_ex(
        workspace_root, tool_name, args_json, NULL, out_block_reason, reason_cap);
}

void
coding_hooks_run_session_start(const char* workspace_root,
                               const char* session_id,
                               const char* source,
                               char**      out_additional_context)
{
    if (out_additional_context) {
        *out_additional_context = NULL;
    }
    ai_coding_hooks_t snap;
    if (!coding_hooks_snapshot_if_enabled(&snap)) {
        return;
    }
    if (snap.session_start_count == 0) {
        return;
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_string(payload, "event", "SessionStart");
    csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
    csilk_json_add_string(payload, "session_id", session_id ? session_id : "");
    csilk_json_add_string(payload, "source", source ? source : "cli");
    char* json_str = csilk_json_serialize(payload, NULL);
    csilk_json_free(payload);

    char* extra_ctx = NULL;
    for (size_t i = 0; i < snap.session_start_count; i++) {
        char so[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        char se[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        int  rc = coding_hooks_exec_cmd(
            workspace_root, snap.session_start[i], json_str, so, sizeof(so), se, sizeof(se));
        if (rc == 0 && so[0]) {
            if (so[0] == '{') {
                (void)coding_hooks_parse_json_stdout(so, NULL, NULL, 0, NULL, &extra_ctx);
            } else {
                (void)coding_hooks_append_context_line(&extra_ctx, so);
            }
        }
    }
    free(json_str);
    if (out_additional_context) {
        *out_additional_context = extra_ctx;
    } else {
        free(extra_ctx);
    }
}

bool
coding_hooks_run_user_prompt_submit(const char* workspace_root,
                                    const char* session_id,
                                    const char* prompt,
                                    char**      out_additional_context,
                                    char*       out_block_reason,
                                    size_t      reason_cap)
{
    if (out_additional_context) {
        *out_additional_context = NULL;
    }
    if (out_block_reason && reason_cap > 0) {
        out_block_reason[0] = '\0';
    }
    ai_coding_hooks_t snap;
    if (!coding_hooks_snapshot_if_enabled(&snap)) {
        return true;
    }
    if (snap.user_prompt_submit_count == 0) {
        return true;
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_string(payload, "event", "UserPromptSubmit");
    csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
    csilk_json_add_string(payload, "session_id", session_id ? session_id : "");
    csilk_json_add_string(payload, "prompt", prompt ? prompt : "");
    char* json_str = csilk_json_serialize(payload, NULL);
    csilk_json_free(payload);

    bool  allowed = true;
    char* extra_ctx = NULL;
    for (size_t i = 0; i < snap.user_prompt_submit_count; i++) {
        char so[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        char se[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        int  rc = coding_hooks_exec_cmd(
            workspace_root, snap.user_prompt_submit[i], json_str, so, sizeof(so), se, sizeof(se));
        if (rc == 2) {
            allowed = false;
            if (out_block_reason && reason_cap > 0) {
                const char* pick = se[0] ? se : so;
                snprintf(out_block_reason,
                         reason_cap,
                         "%s",
                         pick[0] ? pick : "Blocked by UserPromptSubmit hook (exit 2)");
            }
            break;
        }
        if (so[0] == '{') {
            bool jblocked = false;
            char jreason[512] = {0};
            if (coding_hooks_parse_json_stdout(
                    so, &jblocked, jreason, sizeof(jreason), NULL, &extra_ctx) &&
                jblocked) {
                allowed = false;
                if (out_block_reason && reason_cap > 0) {
                    snprintf(out_block_reason,
                             reason_cap,
                             "%s",
                             jreason[0] ? jreason : "Blocked by UserPromptSubmit hook");
                }
                break;
            }
        } else if (rc == 0 && so[0]) {
            (void)coding_hooks_append_context_line(&extra_ctx, so);
        }
    }
    free(json_str);
    if (allowed && out_additional_context) {
        *out_additional_context = extra_ctx;
    } else {
        free(extra_ctx);
    }
    return allowed;
}

void
coding_hooks_run_post_tool(const char* workspace_root,
                           const char* tool_name,
                           const char* args_json,
                           const char* result_json,
                           bool        is_error,
                           long        duration_ms)
{
    ai_coding_hooks_t snap;
    if (!coding_hooks_snapshot_if_enabled(&snap)) {
        return;
    }
    if (snap.post_tool_use_count == 0) {
        return;
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_string(payload, "event", "PostToolUse");
    csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
    csilk_json_add_string(payload, "tool_name", tool_name ? tool_name : "");
    csilk_json_add_bool(payload, "is_error", is_error);
    csilk_json_add_int(payload, "duration_ms", duration_ms);
    if (args_json && args_json[0]) {
        csilk_json_t* pa = csilk_json_parse(args_json);
        if (pa) {
            csilk_json_add_object(payload, "tool_input", pa);
        } else {
            csilk_json_add_string(payload, "tool_input_raw", args_json);
        }
    }
    if (result_json && result_json[0]) {
        /* Cap hook payload size for large tool outputs */
        size_t rlen = strlen(result_json);
        if (rlen > 8192) {
            char* trunc = (char*)malloc(8193);
            if (trunc) {
                memcpy(trunc, result_json, 8192);
                trunc[8192] = '\0';
                csilk_json_add_string(payload, "tool_output_preview", trunc);
                free(trunc);
            }
        } else {
            csilk_json_add_string(payload, "tool_output", result_json);
        }
    }
    char* json_str = csilk_json_serialize(payload, NULL);
    csilk_json_free(payload);

    for (size_t i = 0; i < snap.post_tool_use_count; i++) {
        if (!coding_hooks_matcher_matches(snap.post_tool_matchers[i], tool_name)) {
            continue;
        }
        char msg[256] = {0};
        (void)coding_hooks_exec_cmd_simple(workspace_root, snap.post_tool_use[i], json_str, msg, sizeof(msg));
    }
    free(json_str);
}

void
coding_hooks_run_stop(const char* workspace_root,
                      const char* session_id,
                      const char* status,
                      int         total_tokens,
                      const char* last_message)
{
    ai_coding_hooks_t snap;
    if (!coding_hooks_snapshot_if_enabled(&snap)) {
        return;
    }
    if (snap.stop_count == 0) {
        return;
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_string(payload, "event", "Stop");
    csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
    csilk_json_add_string(payload, "session_id", session_id ? session_id : "");
    csilk_json_add_string(payload, "status", status ? status : "ok");
    csilk_json_add_int(payload, "total_tokens", total_tokens);
    if (last_message && last_message[0]) {
        size_t llen = strlen(last_message);
        if (llen > 4096) {
            char* trunc = (char*)malloc(4097);
            if (trunc) {
                memcpy(trunc, last_message, 4096);
                trunc[4096] = '\0';
                csilk_json_add_string(payload, "last_message", trunc);
                free(trunc);
            }
        } else {
            csilk_json_add_string(payload, "last_message", last_message);
        }
    }
    char* json_str = csilk_json_serialize(payload, NULL);
    csilk_json_free(payload);

    for (size_t i = 0; i < snap.stop_count; i++) {
        char msg[256] = {0};
        (void)coding_hooks_exec_cmd_simple(workspace_root, snap.stop[i], json_str, msg, sizeof(msg));
    }
    free(json_str);
}

bool
coding_hooks_run_pre_compact(const char* workspace_root,
                             const char* session_id,
                             const char* trigger,
                             size_t      message_count,
                             size_t      estimated_tokens,
                             const char* focus,
                             char*       out_block_reason,
                             size_t      reason_cap)
{
    if (out_block_reason && reason_cap > 0) {
        out_block_reason[0] = '\0';
    }
    ai_coding_hooks_t snap;
    if (!coding_hooks_snapshot_if_enabled(&snap)) {
        return true;
    }
    if (snap.pre_compact_count == 0) {
        return true;
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_string(payload, "event", "PreCompact");
    csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
    csilk_json_add_string(payload, "session_id", session_id ? session_id : "");
    csilk_json_add_string(payload, "trigger", trigger ? trigger : "manual");
    csilk_json_add_number(payload, "message_count", (double)message_count);
    csilk_json_add_number(payload, "estimated_tokens", (double)estimated_tokens);
    csilk_json_add_string(payload, "focus", focus ? focus : "");
    char* json_str = csilk_json_serialize(payload, NULL);
    csilk_json_free(payload);

    bool allowed = true;
    for (size_t i = 0; i < snap.pre_compact_count; i++) {
        char msg[512] = {0};
        int  rc = coding_hooks_exec_cmd_simple(workspace_root, snap.pre_compact[i], json_str, msg, sizeof(msg));
        if (rc == 2) {
            allowed = false;
            if (out_block_reason && reason_cap > 0) {
                snprintf(out_block_reason,
                         reason_cap,
                         "%s",
                         msg[0] ? msg : "Blocked by PreCompact hook (exit 2)");
            }
            break;
        }
    }
    free(json_str);
    return allowed;
}

void
coding_hooks_run_post_compact(const char* workspace_root,
                              const char* session_id,
                              const char* trigger,
                              const char* strategy,
                              size_t      messages_compacted,
                              size_t      tokens_before,
                              size_t      tokens_after,
                              const char* summary_preview)
{
    ai_coding_hooks_t snap;
    if (!coding_hooks_snapshot_if_enabled(&snap)) {
        return;
    }
    if (snap.post_compact_count == 0) {
        return;
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_string(payload, "event", "PostCompact");
    csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
    csilk_json_add_string(payload, "session_id", session_id ? session_id : "");
    csilk_json_add_string(payload, "trigger", trigger ? trigger : "manual");
    csilk_json_add_string(payload, "strategy", strategy ? strategy : "heuristic");
    csilk_json_add_number(payload, "messages_compacted", (double)messages_compacted);
    csilk_json_add_number(payload, "tokens_before", (double)tokens_before);
    csilk_json_add_number(payload, "tokens_after", (double)tokens_after);
    if (summary_preview && summary_preview[0]) {
        size_t slen = strlen(summary_preview);
        if (slen > 4096) {
            char* trunc = (char*)malloc(4097);
            if (trunc) {
                memcpy(trunc, summary_preview, 4096);
                trunc[4096] = '\0';
                csilk_json_add_string(payload, "summary_preview", trunc);
                free(trunc);
            }
        } else {
            csilk_json_add_string(payload, "summary_preview", summary_preview);
        }
    }
    char* json_str = csilk_json_serialize(payload, NULL);
    csilk_json_free(payload);

    for (size_t i = 0; i < snap.post_compact_count; i++) {
        char msg[256] = {0};
        (void)coding_hooks_exec_cmd_simple(workspace_root, snap.post_compact[i], json_str, msg, sizeof(msg));
    }
    free(json_str);
}

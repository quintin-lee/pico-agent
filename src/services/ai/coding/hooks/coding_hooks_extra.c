#include "services/ai/coding/hooks/coding_hooks_priv.h"

#include "csilk/csilk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static void
append_context_chunk(char** acc_ptr, size_t* acc_len, const char* chunk)
{
    if (!acc_ptr || !chunk || !chunk[0]) {
        return;
    }
    size_t clen = strlen(chunk);
    size_t cur = *acc_len;
    char*  nb = (char*)realloc(*acc_ptr, cur + clen + 2);
    if (!nb) {
        return;
    }
    if (cur > 0) {
        nb[cur++] = '\n';
    }
    memcpy(nb + cur, chunk, clen);
    cur += clen;
    nb[cur] = '\0';
    *acc_ptr = nb;
    *acc_len = cur;
}

void
coding_hooks_run_session_end(const char* workspace_root,
                             const char* session_id,
                             const char* reason)
{
    ai_coding_hooks_t snap;
    if (!coding_hooks_snapshot_if_enabled(&snap) || snap.session_end_count == 0) {
        return;
    }
    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_string(payload, "event", "SessionEnd");
    csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
    csilk_json_add_string(payload, "session_id", session_id ? session_id : "");
    csilk_json_add_string(payload, "reason", reason ? reason : "exit");
    char* json_str = csilk_json_serialize(payload, NULL);
    csilk_json_free(payload);

    for (size_t i = 0; i < snap.session_end_count; i++) {
        char so[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        char se[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        (void)coding_hooks_exec_cmd_cancel(
            workspace_root, snap.session_end[i], json_str, NULL, so, sizeof(so), se, sizeof(se));
    }
    free(json_str);
}

bool
coding_hooks_run_subagent_start(const char* workspace_root,
                                const char* agent_id,
                                const char* role,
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
    if (!coding_hooks_snapshot_if_enabled(&snap) || snap.subagent_start_count == 0) {
        return true;
    }

    char*  acc_ctx = NULL;
    size_t acc_len = 0;
    bool   allowed = true;

    for (size_t i = 0; i < snap.subagent_start_count; i++) {
        if (!coding_hooks_matcher_matches(snap.subagent_start_matchers[i], role)) {
            continue;
        }
        csilk_json_t* payload = csilk_json_object();
        csilk_json_add_string(payload, "event", "SubagentStart");
        csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
        csilk_json_add_string(payload, "agent_id", agent_id ? agent_id : "");
        csilk_json_add_string(payload, "role", role ? role : "");
        csilk_json_add_string(payload, "prompt", prompt ? prompt : "");
        char* json_str = csilk_json_serialize(payload, NULL);
        csilk_json_free(payload);

        char so[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        char se[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        int  rc = coding_hooks_exec_cmd_cancel(
            workspace_root, snap.subagent_start[i], json_str, NULL, so, sizeof(so), se, sizeof(se));
        free(json_str);

        if (rc == 2) {
            allowed = false;
            if (out_block_reason && reason_cap > 0) {
                const char* pick = se[0] ? se : so;
                snprintf(out_block_reason,
                         reason_cap,
                         "%s",
                         pick[0] ? pick : "Blocked by SubagentStart hook (exit 2)");
            }
            break;
        }
        if (so[0] == '{') {
            bool  jblocked = false;
            char  jreason[512] = {0};
            char* jctx = NULL;
            if (coding_hooks_parse_json_stdout(
                    so, &jblocked, jreason, sizeof(jreason), NULL, &jctx)) {
                if (jblocked) {
                    free(jctx);
                    allowed = false;
                    if (out_block_reason && reason_cap > 0) {
                        snprintf(out_block_reason,
                                 reason_cap,
                                 "%s",
                                 jreason[0] ? jreason : "Blocked by SubagentStart hook");
                    }
                    break;
                }
                if (jctx && jctx[0]) {
                    append_context_chunk(&acc_ctx, &acc_len, jctx);
                }
                free(jctx);
            }
        } else if (rc == 0 && so[0]) {
            append_context_chunk(&acc_ctx, &acc_len, so);
        }
    }

    if (allowed && acc_ctx && out_additional_context) {
        *out_additional_context = acc_ctx;
    } else {
        free(acc_ctx);
    }
    return allowed;
}

void
coding_hooks_run_subagent_stop(const char* workspace_root,
                               const char* agent_id,
                               const char* role,
                               const char* status,
                               int         turns_completed,
                               int         total_tokens,
                               const char* summary)
{
    ai_coding_hooks_t snap;
    if (!coding_hooks_snapshot_if_enabled(&snap) || snap.subagent_stop_count == 0) {
        return;
    }
    char preview[4096];
    snprintf(preview, sizeof(preview), "%s", summary ? summary : "");

    for (size_t i = 0; i < snap.subagent_stop_count; i++) {
        if (!coding_hooks_matcher_matches(snap.subagent_stop_matchers[i], role)) {
            continue;
        }
        csilk_json_t* payload = csilk_json_object();
        csilk_json_add_string(payload, "event", "SubagentStop");
        csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
        csilk_json_add_string(payload, "agent_id", agent_id ? agent_id : "");
        csilk_json_add_string(payload, "role", role ? role : "");
        csilk_json_add_string(payload, "status", status ? status : "");
        csilk_json_add_int(payload, "turns_completed", turns_completed);
        csilk_json_add_int(payload, "total_tokens", total_tokens);
        csilk_json_add_string(payload, "summary", preview);
        char* json_str = csilk_json_serialize(payload, NULL);
        csilk_json_free(payload);

        char so[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        char se[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        (void)coding_hooks_exec_cmd_cancel(
            workspace_root, snap.subagent_stop[i], json_str, NULL, so, sizeof(so), se, sizeof(se));
        free(json_str);
    }
}

coding_hook_perm_decision_t
coding_hooks_run_permission_request(const char* workspace_root,
                                    const char* tool_name,
                                    const char* target,
                                    const char* args_json,
                                    char*       out_reason,
                                    size_t      reason_cap)
{
    if (out_reason && reason_cap > 0) {
        out_reason[0] = '\0';
    }
    ai_coding_hooks_t snap;
    if (!coding_hooks_snapshot_if_enabled(&snap) || snap.permission_request_count == 0) {
        return CODING_HOOK_PERM_UNDECIDED;
    }

    coding_hook_perm_decision_t decision = CODING_HOOK_PERM_UNDECIDED;
    for (size_t i = 0; i < snap.permission_request_count; i++) {
        if (!coding_hooks_matcher_matches(snap.permission_request_matchers[i], tool_name)) {
            continue;
        }
        csilk_json_t* payload = csilk_json_object();
        csilk_json_add_string(payload, "event", "PermissionRequest");
        csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
        csilk_json_add_string(payload, "tool_name", tool_name ? tool_name : "");
        csilk_json_add_string(payload, "target", target ? target : "");
        csilk_json_t* parsed = (args_json && args_json[0]) ? csilk_json_parse(args_json) : NULL;
        if (parsed) {
            csilk_json_add_object(payload, "tool_input", parsed);
        } else if (args_json) {
            csilk_json_add_string(payload, "tool_input_raw", args_json);
        }
        char* json_str = csilk_json_serialize(payload, NULL);
        csilk_json_free(payload);

        char so[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        char se[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        int  rc = coding_hooks_exec_cmd_cancel(workspace_root,
                                              snap.permission_request[i],
                                              json_str,
                                              NULL,
                                              so,
                                              sizeof(so),
                                              se,
                                              sizeof(se));
        free(json_str);

        if (rc == 2) {
            if (out_reason && reason_cap > 0) {
                const char* pick = se[0] ? se : so;
                snprintf(out_reason,
                         reason_cap,
                         "%s",
                         pick[0] ? pick : "Denied by PermissionRequest hook (exit 2)");
            }
            return CODING_HOOK_PERM_DENY;
        }
        if (so[0] == '{') {
            csilk_json_t* obj = csilk_json_parse(so);
            if (obj && csilk_json_is_object(obj)) {
                const char* dec = csilk_json_get_string(obj, "decision");
                const char* rsn = csilk_json_get_string(obj, "reason");
                if (!rsn || !rsn[0]) {
                    rsn = csilk_json_get_string(obj, "stopReason");
                }
                const csilk_json_t* hso = csilk_json_get(obj, "hookSpecificOutput");
                if ((!dec || !dec[0]) && hso && csilk_json_is_object(hso)) {
                    const csilk_json_t* hdec = csilk_json_get(hso, "decision");
                    if (hdec && csilk_json_is_string(hdec)) {
                        dec = csilk_json_string_value(hdec);
                    } else if (hdec && csilk_json_is_object(hdec)) {
                        dec = csilk_json_get_string(hdec, "behavior");
                        if (!rsn || !rsn[0]) {
                            rsn = csilk_json_get_string(hdec, "message");
                        }
                    }
                }
                const csilk_json_t* cont = csilk_json_get(obj, "continue");
                if ((dec && (strcasecmp(dec, "deny") == 0 || strcasecmp(dec, "block") == 0)) ||
                    (cont && csilk_json_is_bool(cont) && !csilk_json_as_bool(cont, true))) {
                    if (out_reason && reason_cap > 0) {
                        snprintf(out_reason,
                                 reason_cap,
                                 "%s",
                                 (rsn && rsn[0]) ? rsn : "Denied by PermissionRequest hook");
                    }
                    csilk_json_free(obj);
                    return CODING_HOOK_PERM_DENY;
                }
                if (dec && (strcasecmp(dec, "allow") == 0 || strcasecmp(dec, "approve") == 0)) {
                    decision = CODING_HOOK_PERM_ALLOW;
                    if (out_reason && reason_cap > 0 && rsn && rsn[0]) {
                        snprintf(out_reason, reason_cap, "%s", rsn);
                    }
                }
            }
            csilk_json_free(obj);
        }
    }
    return decision;
}

void
coding_hooks_run_notification(const char* workspace_root,
                              const char* session_id,
                              const char* notif_type,
                              const char* title,
                              const char* message)
{
    ai_coding_hooks_t snap;
    if (!coding_hooks_snapshot_if_enabled(&snap) || snap.notification_count == 0) {
        return;
    }
    for (size_t i = 0; i < snap.notification_count; i++) {
        if (!coding_hooks_matcher_matches(snap.notification_matchers[i], notif_type)) {
            continue;
        }
        csilk_json_t* payload = csilk_json_object();
        csilk_json_add_string(payload, "event", "Notification");
        csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
        csilk_json_add_string(payload, "session_id", session_id ? session_id : "");
        csilk_json_add_string(payload, "notification_type", notif_type ? notif_type : "info");
        csilk_json_add_string(payload, "title", title ? title : "");
        csilk_json_add_string(payload, "message", message ? message : "");
        char* json_str = csilk_json_serialize(payload, NULL);
        csilk_json_free(payload);

        char so[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        char se[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        (void)coding_hooks_exec_cmd_cancel(
            workspace_root, snap.notification[i], json_str, NULL, so, sizeof(so), se, sizeof(se));
        free(json_str);
    }
}

coding_hook_elicit_action_t
coding_hooks_run_elicitation(const char* workspace_root,
                             const char* server_name,
                             const char* message,
                             const char* schema_json,
                             char**      out_content_json)
{
    if (out_content_json) {
        *out_content_json = NULL;
    }
    ai_coding_hooks_t snap;
    if (!coding_hooks_snapshot_if_enabled(&snap) || snap.elicitation_count == 0) {
        return CODING_HOOK_ELICIT_UNDECIDED;
    }
    for (size_t i = 0; i < snap.elicitation_count; i++) {
        if (!coding_hooks_matcher_matches(snap.elicitation_matchers[i], server_name)) {
            continue;
        }
        csilk_json_t* payload = csilk_json_object();
        csilk_json_add_string(payload, "event", "Elicitation");
        csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
        csilk_json_add_string(payload, "server_name", server_name ? server_name : "");
        csilk_json_add_string(payload, "message", message ? message : "");
        if (schema_json && schema_json[0]) {
            csilk_json_t* sobj = csilk_json_parse(schema_json);
            if (sobj) {
                csilk_json_add_object(payload, "requestedSchema", sobj);
            } else {
                csilk_json_add_string(payload, "requestedSchema_raw", schema_json);
            }
        }
        char* json_str = csilk_json_serialize(payload, NULL);
        csilk_json_free(payload);

        char so[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        char se[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
        int  rc = coding_hooks_exec_cmd_cancel(
            workspace_root, snap.elicitation[i], json_str, NULL, so, sizeof(so), se, sizeof(se));
        free(json_str);

        if (rc == 2) {
            return CODING_HOOK_ELICIT_DECLINE;
        }
        if (so[0] == '{') {
            csilk_json_t* obj = csilk_json_parse(so);
            if (obj && csilk_json_is_object(obj)) {
                const char* act = csilk_json_get_string(obj, "action");
                if (!act || !act[0]) {
                    act = csilk_json_get_string(obj, "decision");
                }
                if (act && (strcasecmp(act, "accept") == 0 || strcasecmp(act, "allow") == 0)) {
                    const csilk_json_t* content = csilk_json_get(obj, "content");
                    if (content && out_content_json) {
                        *out_content_json = csilk_json_serialize(content, NULL);
                    }
                    csilk_json_free(obj);
                    return CODING_HOOK_ELICIT_ACCEPT;
                }
                if (act && (strcasecmp(act, "cancel") == 0)) {
                    csilk_json_free(obj);
                    return CODING_HOOK_ELICIT_CANCEL;
                }
                if (act && (strcasecmp(act, "decline") == 0 || strcasecmp(act, "deny") == 0 ||
                            strcasecmp(act, "block") == 0)) {
                    csilk_json_free(obj);
                    return CODING_HOOK_ELICIT_DECLINE;
                }
            }
            csilk_json_free(obj);
        }
    }
    return CODING_HOOK_ELICIT_UNDECIDED;
}

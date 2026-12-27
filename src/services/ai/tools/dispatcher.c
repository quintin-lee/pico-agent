#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/mask.h"
#include "services/ai/tools/tool_args_repair.h"
#include "services/ai/tools/tool_feedback.h"
#include "services/ai/tools/tool_helpers.h"
#include "services/ai/tools/validation.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/tools/mcp/mcp_bridge.h"
#include "services/ai/runner/runner_broker.h"
#include "services/ai/policy/policy.h"
#include "services/ai/policy/permission.h"
#include "services/ai/policy/audit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/**
 * @brief Check whether a tool should be blocked from mutating in ratio-only privacy mode.
 *
 * Decides directly from tool meta-attributes (is_mutation / permission) and unified permission levels,
 * avoiding drift from manually maintained name allow/deny lists as tools evolve; only non-financial
 * structural tools (categories/tags/memory) that explicitly declare ratio_only_allowed are allowed.
 */
static bool
is_ratio_only_blocked_write_tool(const ai_tool_t* tool, const char* tool_name)
{
    if (!tool || tool->ratio_only_allowed) {
        return false;
    }
    return tool->is_mutation || tool->permission >= AI_PERM_WRITE ||
           ai_permission_get_level(tool_name) >= AI_PERM_WRITE;
}

static bool
is_error_meta_key(const char* k)
{
    if (!k) {
        return false;
    }
    return strcmp(k, "error") == 0 || strcmp(k, "reason") == 0 || strcmp(k, "code") == 0 ||
           strcmp(k, "note") == 0 || strcmp(k, "message") == 0 ||
           strcmp(k, "confirmation_required") == 0 || strcmp(k, "requires_confirmation") == 0 ||
           strcmp(k, "draft_id") == 0;
}

bool
ai_tool_result_is_error(const char* result_json)
{
    if (!result_json || !result_json[0]) {
        return true;
    }
    csilk_json_t* parsed = csilk_json_parse(result_json);
    if (!parsed) {
        return false;
    }
    bool is_err = false;
    if (csilk_json_is_object(parsed)) {
        const csilk_json_t* err_v = csilk_json_get(parsed, "error");
        if (err_v && !csilk_json_is_null(err_v) &&
            !(csilk_json_is_bool(err_v) && !csilk_json_bool_value(err_v))) {
            is_err = true;
        }
    }
    csilk_json_free(parsed);
    return is_err;
}

static bool
ai_tool_result_is_pure_error(const char* result_json)
{
    if (!result_json || !result_json[0]) {
        return true;
    }
    csilk_json_t* parsed = csilk_json_parse(result_json);
    if (!parsed) {
        return false;
    }
    bool pure = false;
    if (csilk_json_is_object(parsed)) {
        const csilk_json_t* err_v = csilk_json_get(parsed, "error");
        if (err_v && !csilk_json_is_null(err_v) &&
            !(csilk_json_is_bool(err_v) && !csilk_json_bool_value(err_v))) {
            pure = true;
            size_t n = csilk_json_object_size(parsed);
            for (size_t i = 0; i < n; i++) {
                if (!is_error_meta_key(csilk_json_object_key(parsed, i))) {
                    pure = false;
                    break;
                }
            }
        }
    }
    csilk_json_free(parsed);
    return pure;
}

char*
ai_tool_dispatch_parsed(const ai_tool_context_t* ctx,
                        const char*              tool_name,
                        const csilk_json_t*      args)
{
    /* Compute a hash of request arguments for full-flow auditing */
    char args_hash[65] = {0};
    ai_confirmation_hash_args(args, args_hash, sizeof(args_hash));

    /* 1. Authentication check (Authentication) */
    if (!ctx || ctx->user_id <= 0) {
        ai_audit_record_t audit = {
            .stage = AI_AUDIT_STAGE_REJECTION,
            .actor_id = ctx ? ctx->user_id : 0,
            .session_id = ctx ? ctx->session_id : 0,
            .risk = AI_RISK_READ_ONLY,
            .timestamp = (int64_t)time(NULL),
            .success = false,
        };
        snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name ? tool_name : "unknown");
        snprintf(audit.arguments_hash, sizeof(audit.arguments_hash), "%s", args_hash);
        snprintf(audit.error_message,
                 sizeof(audit.error_message),
                 "%s",
                 "Authentication failed: invalid user context");
        snprintf(audit.result_summary,
                 sizeof(audit.result_summary),
                 "%s",
                 "Rejected unauthenticated execution request");
        ai_audit_log(&audit);

        return strdup("{\"error\":\"unauthorized: unauthenticated user context\"}");
    }

    if (!tool_name || !tool_name[0]) {
        return strdup("{\"error\":\"missing tool name\"}");
    }

    ai_privacy_mode_t privacy_mode = ai_tool_effective_privacy_mode(ctx);

    /* 1.5 MCP prefix routing (MCP Tool Resolver) - remote tools go directly through mcp_bridge dispatch,
       without entering built-in ai_tool_find / schema / business validation; R-MCP policy and audit are done in bridge.
       Remote results must also be PII-redacted before being fed back to the LLM. */
    if (strncmp(tool_name, "mcp__", 5) == 0 || strncmp(tool_name, "mcp:", 4) == 0) {
        if (privacy_mode == AI_PRIVACY_RATIO_ONLY) {
            ai_audit_record_t audit = {
                .stage = AI_AUDIT_STAGE_REJECTION,
                .actor_id = ctx->user_id,
                .session_id = ctx->session_id,
                .risk = AI_RISK_MEDIUM,
                .timestamp = (int64_t)time(NULL),
                .success = false,
            };
            snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name);
            snprintf(audit.arguments_hash, sizeof(audit.arguments_hash), "%s", args_hash);
            snprintf(audit.error_message,
                     sizeof(audit.error_message),
                     "%s",
                     "MCP tool blocked in AI ratio_only privacy mode");
            snprintf(audit.result_summary,
                     sizeof(audit.result_summary),
                     "%s",
                     "Blocked external MCP call under ratio_only privacy mode");
            ai_audit_log(&audit);
            return strdup("{\"error\":\"AI "
                          "ratio-only privacy mode (ratio_only) is enabled; external MCP tool calls are forbidden.\"}");
        }
        char* mcp_result = mcp_bridge_dispatch(ctx, tool_name, args);
        char* masked = ai_mask_tool_result_ex(tool_name, mcp_result, privacy_mode);
        free(mcp_result);
        return masked ? masked : strdup("{\"error\":\"empty tool execution result\"}");
    }

    if (strncmp(tool_name, "mcp_local__", 11) == 0 || strncmp(tool_name, "mcp_local:", 10) == 0) {
        if (privacy_mode == AI_PRIVACY_RATIO_ONLY) {
            ai_audit_record_t audit = {
                .stage = AI_AUDIT_STAGE_REJECTION,
                .actor_id = ctx->user_id,
                .session_id = ctx->session_id,
                .risk = AI_RISK_MEDIUM,
                .timestamp = (int64_t)time(NULL),
                .success = false,
            };
            snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name);
            snprintf(audit.arguments_hash, sizeof(audit.arguments_hash), "%s", args_hash);
            snprintf(audit.error_message,
                     sizeof(audit.error_message),
                     "%s",
                     "Local MCP tool blocked in AI ratio_only privacy mode");
            snprintf(audit.result_summary,
                     sizeof(audit.result_summary),
                     "%s",
                     "Blocked local MCP call under ratio_only privacy mode");
            ai_audit_log(&audit);
            return strdup("{\"error\":\"AI "
                          "ratio-only privacy mode (ratio_only) is enabled; external MCP tool calls are forbidden.\"}");
        }
        if (!ctx->workspace_root[0]) {
            return strdup("{\"error\":\"local_mcp_disabled: no workspace configured\"}");
        }
        char* mcp_res = coding_local_mcp_dispatch_cancel(
            ctx->workspace_root, tool_name, args, ctx->cancel_token);
        char* masked = ai_mask_tool_result_ex(tool_name, mcp_res, privacy_mode);
        free(mcp_res);
        {
            ai_audit_record_t audit = {
                .stage = AI_AUDIT_STAGE_EXECUTION,
                .actor_id = ctx->user_id,
                .session_id = ctx->session_id,
                .risk = AI_RISK_MEDIUM,
                .timestamp = (int64_t)time(NULL),
                .success = (masked != NULL),
            };
            snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name);
            snprintf(audit.arguments_hash, sizeof(audit.arguments_hash), "%s", args_hash);
            snprintf(audit.result_summary,
                     sizeof(audit.result_summary),
                     "%s",
                     "Dispatched local MCP tool");
            ai_audit_log(&audit);
        }
        return masked ? masked : strdup("{\"error\":\"empty local MCP tool result\"}");
    }

    /* 2. Tool Resolver */
    const ai_tool_t* tool = ai_tool_find(tool_name);
    if (!tool) {
        ai_audit_record_t audit = {
            .stage = AI_AUDIT_STAGE_REJECTION,
            .actor_id = ctx->user_id,
            .session_id = ctx->session_id,
            .risk = AI_RISK_LOW,
            .timestamp = (int64_t)time(NULL),
            .success = false,
        };
        snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name ? tool_name : "");
        snprintf(audit.arguments_hash, sizeof(audit.arguments_hash), "%s", args_hash);
        snprintf(audit.error_message, sizeof(audit.error_message), "%s", "Unknown tool");
        snprintf(audit.result_summary,
                 sizeof(audit.result_summary),
                 "%s",
                 "Tool not registered in registry");
        ai_audit_log(&audit);

        char* unknown_res = ai_tool_feedback_unknown_tool_json(tool_name);
        return unknown_res ? unknown_res : strdup("{\"error\":\"unknown tool\"}");
    }

    if (tool->is_coding_tool && !ctx->workspace_root[0] && !ctx->runner_id[0]) {
        return strdup("{\"error\":\"coding_tools_disabled: no local workspace or paired runner configured\"}");
    }

    if (tool->internal_only && ctx->forbid_internal) {
        ai_audit_record_t audit = {
            .stage = AI_AUDIT_STAGE_REJECTION,
            .actor_id = ctx->user_id,
            .session_id = ctx->session_id,
            .risk = tool->risk,
            .timestamp = (int64_t)time(NULL),
            .success = false,
        };
        snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name ? tool_name : "");
        snprintf(audit.arguments_hash, sizeof(audit.arguments_hash), "%s", args_hash);
        snprintf(audit.error_message,
                 sizeof(audit.error_message),
                 "%s",
                 "Internal-only tool blocked from LLM runtime");
        snprintf(audit.result_summary,
                 sizeof(audit.result_summary),
                 "%s",
                 "Blocked internal_only tool execution from model dispatch");
        ai_audit_log(&audit);

        return strdup("{\"error\":\"internal_only_tool: blocked from model dispatch\"}");
    }

    if (privacy_mode == AI_PRIVACY_RATIO_ONLY &&
        is_ratio_only_blocked_write_tool(tool, tool_name)) {
        ai_audit_record_t audit = {
            .stage = AI_AUDIT_STAGE_REJECTION,
            .actor_id = ctx->user_id,
            .session_id = ctx->session_id,
            .risk = tool->risk,
            .timestamp = (int64_t)time(NULL),
            .success = false,
        };
        snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name ? tool_name : "");
        snprintf(audit.arguments_hash, sizeof(audit.arguments_hash), "%s", args_hash);
        snprintf(audit.error_message,
                 sizeof(audit.error_message),
                 "%s",
                 "Write proposal blocked in AI ratio_only privacy mode");
        snprintf(audit.result_summary,
                 sizeof(audit.result_summary),
                 "%s",
                 "Blocked write proposal under ratio_only privacy mode");
        ai_audit_log(&audit);

        return strdup("{\"error\":\"AI "
                      "ratio-only privacy mode (ratio_only) is enabled; write-operation proposals are forbidden;"
                      "to execute write operations, disable ratio-only mode or switch to a local model.\"}");
    }

    /* 3. Schema Validator */
    char err_buf[256] = {0}, val_code[48] = {0}, val_field[128] = {0};
    if (ai_tool_validate_args_ex(tool->parameters_schema, args, err_buf, sizeof(err_buf),
                                 val_code, sizeof(val_code), val_field, sizeof(val_field)) != 0) {
        ai_audit_record_t audit = {
            .stage = AI_AUDIT_STAGE_REJECTION,
            .actor_id = ctx->user_id,
            .session_id = ctx->session_id,
            .risk = tool->risk,
            .timestamp = (int64_t)time(NULL),
            .success = false,
        };
        snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name ? tool_name : "");
        snprintf(audit.arguments_hash, sizeof(audit.arguments_hash), "%s", args_hash);
        snprintf(audit.error_message,
                 sizeof(audit.error_message),
                 "%.127s",
                 err_buf[0] ? err_buf : "Schema validation failed");
        snprintf(audit.result_summary,
                 sizeof(audit.result_summary),
                 "%s",
                 "Arguments rejected by JSON schema");
        ai_audit_log(&audit);

        csilk_json_t* err_obj = csilk_json_object();
        csilk_json_add_string(err_obj, "error", err_buf[0] ? err_buf : "schema validation failed");
        if (val_code[0]) {
            csilk_json_add_string(err_obj, "code", val_code);
        }
        if (val_field[0]) {
            csilk_json_add_string(err_obj, "field", val_field);
        }
        size_t len = 0;
        char*  err_str = csilk_json_serialize(err_obj, &len);
        csilk_json_free(err_obj);
        return err_str ? err_str : strdup("{\"error\":\"schema validation failed\"}");
    }

    /* 4. Business Validator */
    if (tool->validate) {
        if (tool->validate(tool, args, err_buf, sizeof(err_buf)) != 0) {
            ai_audit_record_t audit = {
                .stage = AI_AUDIT_STAGE_REJECTION,
                .actor_id = ctx->user_id,
                .session_id = ctx->session_id,
                .risk = tool->risk,
                .timestamp = (int64_t)time(NULL),
                .success = false,
            };
            snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name ? tool_name : "");
            snprintf(audit.arguments_hash, sizeof(audit.arguments_hash), "%s", args_hash);
            snprintf(audit.error_message,
                     sizeof(audit.error_message),
                     "%.127s",
                     err_buf[0] ? err_buf : "Business validation failed");
            snprintf(audit.result_summary,
                     sizeof(audit.result_summary),
                     "%s",
                     "Arguments rejected by tool custom validator");
            ai_audit_log(&audit);

            csilk_json_t* err_obj = csilk_json_object();
            csilk_json_add_string(
                err_obj, "error", err_buf[0] ? err_buf : "business validation failed");
            size_t len = 0;
            char*  err_str = csilk_json_serialize(err_obj, &len);
            csilk_json_free(err_obj);
            return err_str ? err_str : strdup("{\"error\":\"business validation failed\"}");
        }
    }

    /* 5. Unified security policy & risk evaluation (Policy & Risk Evaluation)
     * Second gate is read-only: loop.c's outer evaluation already counted the frequency, no double counting here */
    ai_policy_decision_t* decision = ai_policy_evaluate_ctx(
        ctx->user_id, ctx->session_id, tool_name, args, AI_RISK_NO_OVERRIDE, ctx->workspace_root,
        false);
    if (!decision || !decision->allowed) {
        const char*       reason = decision ? decision->reason : "Policy rejection";
        ai_audit_record_t audit = {
            .stage = AI_AUDIT_STAGE_REJECTION,
            .actor_id = ctx->user_id,
            .session_id = ctx->session_id,
            .risk = decision ? decision->risk_level : tool->risk,
            .timestamp = (int64_t)time(NULL),
            .success = false,
        };
        snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name ? tool_name : "");
        snprintf(audit.arguments_hash, sizeof(audit.arguments_hash), "%s", args_hash);
        snprintf(audit.error_message, sizeof(audit.error_message), "%.127s", reason ? reason : "");
        snprintf(audit.result_summary,
                 sizeof(audit.result_summary),
                 "%s",
                 "Operation blocked by Policy Engine");
        ai_audit_log(&audit);

        csilk_json_t* err_obj = csilk_json_object();
        csilk_json_add_string(err_obj, "error", reason);
        size_t len = 0;
        char*  err_str = csilk_json_serialize(err_obj, &len);
        csilk_json_free(err_obj);
        if (decision) {
            ai_policy_decision_free(decision);
        }
        return err_str ? err_str : strdup("{\"error\":\"policy check failed\"}");
    }

    ai_risk_level_t effective_risk = decision->risk_level;
    ai_policy_decision_free(decision);

    /* 6. Normalize Args */
    csilk_json_t* normalized = ai_tool_normalize_args(tool->parameters_schema, args);

    /* 7. Execution - if a remote Runner is bound, Coding tools are always forwarded to the local Runner and never executed on the cloud host */
    char* result = NULL;
    if (tool->is_coding_tool && ctx->runner_id[0] != '\0') {
        size_t      alen = 0;
        const char* args_src = NULL;
        char*       args_ser = csilk_json_serialize(normalized ? normalized : args, &alen);
        args_src = args_ser ? args_ser : "{}";
        runner_broker_dispatch_tool(ctx->user_id,
                                    ctx->runner_id,
                                    ctx->tool_call_id,
                                    tool_name,
                                    args_src,
                                    ctx->sandbox_mode,
                                    ctx->cancel_token,
                                    60000,
                                    ctx->on_output_chunk,
                                    ctx->on_file_diff,
                                    ctx->callback_udata,
                                    &result);
        free(args_ser);
    } else if (tool->execute) {
        result = tool->execute(tool, ctx, normalized);
    } else {
        result = strdup("{\"error\":\"tool executor not implemented\"}");
    }

    if (normalized) {
        csilk_json_free(normalized);
    }

    bool pure_err = ai_tool_result_is_pure_error(result);

    /* Data redaction layer: only pure error metadata and Coding tools (preserving source/line numbers/diffs verbatim) skip redaction;
       all other business fields or non-JSON payloads are forced through redaction to prevent forged `"error":` from bypassing PII/amount redaction. */
    if (result && !pure_err && !tool->is_coding_tool) {
        char* masked = ai_mask_tool_result_ex(tool_name, result, privacy_mode);
        if (masked) {
            free(result);
            result = masked;
        }
    }

    /* 8. Audit archive (Audit) */
    bool              is_err = ai_tool_result_is_error(result);
    ai_audit_record_t audit = {
        .stage = (strncmp(tool_name, "propose_", 8) == 0)
                     ? AI_AUDIT_STAGE_PROPOSAL
                     : ((strncmp(tool_name, "confirm_", 8) == 0) ? AI_AUDIT_STAGE_CONFIRMATION
                                                                 : AI_AUDIT_STAGE_EXECUTION),
        .actor_id = ctx->user_id,
        .session_id = ctx->session_id,
        .risk = effective_risk,
        .timestamp = (int64_t)time(NULL),
        .success = !is_err,
    };
    snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name ? tool_name : "");
    snprintf(audit.arguments_hash, sizeof(audit.arguments_hash), "%s", args_hash);
    if (is_err) {
        snprintf(
            audit.error_message, sizeof(audit.error_message), "%s", "Tool returned error payload");
    }
    snprintf(audit.result_summary,
             sizeof(audit.result_summary),
             "%s",
             is_err ? "Operation failed" : "Operation succeeded");
    ai_audit_log(&audit);

    return result ? result : strdup("{\"error\":\"empty tool execution result\"}");
}

char*
ai_tool_dispatch(const ai_tool_context_t* ctx,
                 const char*              tool_name,
                 const char*              raw_arguments_json)
{
    if (!tool_name || !raw_arguments_json) {
        return strdup("{\"error\":\"missing tool_name or raw_arguments_json\"}");
    }

    csilk_json_t* args = ai_tool_args_parse_or_repair(raw_arguments_json, NULL);
    if (!args) {
        return strdup("{\"error\":\"invalid json arguments\"}");
    }

    char* result = ai_tool_dispatch_parsed(ctx, tool_name, args);
    csilk_json_free(args);
    return result;
}

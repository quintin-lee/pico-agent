#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/projection.h"
#include "services/ai/tools/mask.h"
#include "services/ai/tools/tool_helpers.h"
#include "services/ai/tools/validation.h"
#include "services/ai/coding/coding_local_mcp.h"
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
 * @brief 判断工具在纯比例隐私模式下是否应被禁止写拦截。
 *
 * 直接基于工具元属性（is_mutation / permission）及统一权限等级判定，
 * 避免手工名称白/黑名单随工具演进产生拼写或漏配漂移；仅显式声明
 * ratio_only_allowed 的非资金结构类工具（分类/标签/记忆）允许放行。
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
    /* 计算请求参数哈希用于全流程审计 */
    char args_hash[65] = {0};
    ai_confirmation_hash_args(args, args_hash, sizeof(args_hash));

    /* 1. 认证检验 (Authentication) */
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

    /* 1.5 MCP 前缀路由 (MCP Tool Resolver) — 远端工具直接经 mcp_bridge 分发，
       不进入内置 ai_tool_find / schema / 业务校验；R-MCP 策略与审计在 bridge 内完成。
       远端结果同样必须 PII 脱敏后再回灌 LLM。 */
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
            return strdup("{\"error\":\"当前已开启 AI "
                          "纯比例隐私模式（ratio_only），已禁止调用外部 MCP 工具。\"}");
        }
        char* mcp_result = mcp_bridge_dispatch(ctx, tool_name, args);
        char* masked = ai_mask_tool_result_ex(tool_name, mcp_result, privacy_mode);
        free(mcp_result);
        return masked ? masked : strdup("{\"error\":\"empty tool execution result\"}");
    }

    if (strncmp(tool_name, "mcp_local__", 11) == 0 || strncmp(tool_name, "mcp_local:", 10) == 0) {
        if (!ctx->workspace_root[0]) {
            return strdup("{\"error\":\"local_mcp_disabled: no workspace configured\"}");
        }
        char* mcp_res = coding_local_mcp_dispatch_cancel(
            ctx->workspace_root, tool_name, args, ctx->cancel_token);
        return mcp_res ? mcp_res : strdup("{\"error\":\"empty local MCP tool result\"}");
    }

    /* 2. 工具寻址 (Tool Resolver) */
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

        return strdup("{\"error\":\"unknown tool\"}");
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
                 "Blocked financial write proposal under ratio_only privacy mode");
        ai_audit_log(&audit);

        return strdup("{\"error\":\"当前已开启 AI "
                      "纯比例隐私模式（ratio_only），已禁止读取历史金额或执行资金写入提案；"
                      "如需记账/修改记录，请关闭纯比例模式或切换本地模型。\"}");
    }

    /* 3. 参数模式校验 (Schema Validator) */
    char err_buf[256] = {0};
    if (ai_tool_validate_args(tool->parameters_schema, args, err_buf, sizeof(err_buf)) != 0) {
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
        size_t len = 0;
        char*  err_str = csilk_json_serialize(err_obj, &len);
        csilk_json_free(err_obj);
        return err_str ? err_str : strdup("{\"error\":\"schema validation failed\"}");
    }

    /* 4. 业务校验 (Business Validator) */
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

    /* 5. 统一安全策略与风控评估 (Policy & Risk Evaluation)
     * 二道门只读：loop.c 的外层评估已计入频次，这里不重复计数 */
    ai_policy_decision_t* decision = ai_policy_evaluate_ex(
        ctx->user_id, ctx->session_id, tool_name, args, AI_RISK_NO_OVERRIDE, false);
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

    /* 6. 参数规范化 (Normalize Args) */
    csilk_json_t* normalized = ai_tool_normalize_args(tool->parameters_schema, args);

    /* 7. 执行器调用 (Execution) — 若绑定了远程 Runner，Coding 工具一律转发至本地 Runner 执行，绝不在云端宿主机执行 */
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

    /* 语义精简投影 (Semantic Projection for Compact Tool Results) */
    if (result && !pure_err && !tool->is_coding_tool) {
        char* projected = ai_project_tool_result(tool_name, result);
        if (projected) {
            free(result);
            result = projected;
        }
    }

    /* 数据脱敏层：仅纯错误元信息及 Coding 工具（保留源码/行号/diff 原貌）跳过脱敏；
       其余业务字段或非 JSON 载荷强制经脱敏层，防止伪造 `"error":` 绕过 PII/金额脱敏。 */
    if (result && !pure_err && !tool->is_coding_tool) {
        char* masked = ai_mask_tool_result_ex(tool_name, result, privacy_mode);
        if (masked) {
            free(result);
            result = masked;
        }
    }

    /* 8. 审计归档 (Audit) */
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

    csilk_json_t* args = csilk_json_parse(raw_arguments_json);
    if (!args) {
        return strdup("{\"error\":\"invalid json arguments\"}");
    }

    char* result = ai_tool_dispatch_parsed(ctx, tool_name, args);
    csilk_json_free(args);
    return result;
}

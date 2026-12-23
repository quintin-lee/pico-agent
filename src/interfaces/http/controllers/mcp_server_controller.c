#include "interfaces/http/controllers/mcp_server_controller.h"

#include "csilk/csilk.h"
#include "common/ctx.h"
#include "common/jwt.h"
#include "common/db.h"
#include "services/ai/ai_tools.h"
#include "services/ai/policy/policy.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/validation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 取 JSON-RPC 请求体的 method 字符串；缺失返回 NULL */
static const char*
mcp_req_method(const csilk_json_t* body)
{
    const csilk_json_t* m = csilk_json_get(body, "method");
    if (csilk_json_is_string(m)) {
        return csilk_json_string_value(m);
    }
    return NULL;
}

/* 取 JSON-RPC 请求体顶层 "id"（JSON 值，可为 number/string/null）；缺失 NULL */
static const csilk_json_t*
mcp_req_id(const csilk_json_t* body)
{
    return csilk_json_get(body, "id");
}

/* 取 JSON-RPC 请求体 "params" 对象；缺失返回空对象（调用方 free） */
static csilk_json_t*
mcp_req_params(const csilk_json_t* body)
{
    const csilk_json_t* p = csilk_json_get(body, "params");
    return p ? csilk_json_copy(p) : csilk_json_object();
}

/* 组装 JSON-RPC 成功/错误响应并写出（csilk_json 接管所有权，不 free） */
static void
mcp_send_response(csilk_ctx_t*        c,
                  const csilk_json_t* id,
                  csilk_json_t*       result,
                  int                 error_code,
                  const char*         error_msg)
{
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "jsonrpc", "2.0");
    if (id && !csilk_json_is_null(id)) {
        /* id 指向请求体子树（body 所有）；add_object 会夺取节点所有权，
           故先深拷贝再入 resp，避免在 body 释放后 use-after-free。 */
        csilk_json_add_object(resp, "id", csilk_json_copy((csilk_json_t*)id));
    } else {
        csilk_json_add_null(resp, "id");
    }
    if (error_code != 0) {
        csilk_json_t* err = csilk_json_object();
        csilk_json_add_int(err, "code", (int)error_code);
        csilk_json_add_string(err, "message", error_msg ? error_msg : "internal error");
        csilk_json_add_object(resp, "error", err);
    } else {
        csilk_json_add_object(resp, "result", result ? result : csilk_json_object());
    }
    csilk_json(c, CSILK_STATUS_OK, resp);
}

/* initialize：回服务器能力声明 */
static void
mcp_handle_initialize(csilk_ctx_t* c, const csilk_json_t* body)
{
    (void)body;
    csilk_json_t* result = csilk_json_object();
    csilk_json_add_string(result, "protocolVersion", "2024-11-05");

    csilk_json_t* server_info = csilk_json_object();
    csilk_json_add_string(server_info, "name", "minefolio");
    csilk_json_add_string(server_info, "version", "1.0.0");
    csilk_json_add_object(result, "serverInfo", server_info);

    csilk_json_t* caps = csilk_json_object();
    csilk_json_add_object(caps, "tools", csilk_json_object());
    csilk_json_add_object(caps, "resources", csilk_json_object());
    csilk_json_add_object(caps, "prompts", csilk_json_object());
    csilk_json_add_object(result, "capabilities", caps);

    mcp_send_response(c, mcp_req_id(body), result, 0, NULL);
}

typedef struct {
    const char* uri;
    const char* name;
    const char* description;
    const char* mime_type;
    const char* tool_name;
} mcp_resource_def_t;

static const mcp_resource_def_t g_mcp_resources[] = {
    {
        .uri         = "minefolio://summary/overview",
        .name        = "Portfolio & Finance Summary",
        .description = "Read-only summary of net worth, assets, liabilities, and recent cashflow.",
        .mime_type   = "application/json",
        .tool_name   = "get_summary",
    },
    {
        .uri         = "minefolio://budgets/current",
        .name        = "Current Budgets Status",
        .description = "Read-only status of active budgets and current period utilization.",
        .mime_type   = "application/json",
        .tool_name   = "get_budget_status",
    },
    {
        .uri         = "minefolio://accounts/list",
        .name        = "Financial Accounts List",
        .description = "Read-only list of configured accounts and current balances.",
        .mime_type   = "application/json",
        .tool_name   = "get_accounts",
    },
};

typedef struct {
    const char* name;
    const char* description;
    const char* arg_name;
    const char* arg_description;
    const char* default_arg;
    const char* template_fmt;
} mcp_prompt_def_t;

static const mcp_prompt_def_t g_mcp_prompts[] = {
    {
        .name            = "monthly-review",
        .description     = "Review monthly income, expenses, and budget pacing using read-only ledger resources.",
        .arg_name        = "month",
        .arg_description = "Target month in YYYY-MM format (optional; defaults to current month).",
        .default_arg     = "current month",
        .template_fmt    = "Perform a structured monthly financial review for %s. Read "
                           "minefolio://summary/overview, minefolio://budgets/current, and "
                           "minefolio://accounts/list, then summarize savings rate, overspent "
                           "categories, and concrete next-month adjustments.",
    },
    {
        .name            = "portfolio-health",
        .description     = "Evaluate asset allocation, cash buffers, and risk exposure from read-only data.",
        .arg_name        = "focus",
        .arg_description = "Optional emphasis such as allocation, liquidity, or concentration.",
        .default_arg     = "overall balance and liquidity",
        .template_fmt    = "Assess portfolio health focusing on %s. Read minefolio://summary/overview "
                           "and minefolio://accounts/list, then highlight concentration risks, cash "
                           "buffer adequacy, and actionable rebalancing observations.",
    },
};

/* 共享 AI 策略评估：拦截未授权或需确认的工具调用并直接发送 -32003 */
static bool
mcp_check_tool_policy(csilk_ctx_t*        c,
                      const csilk_json_t* body,
                      int64_t             user_id,
                      const char*         tool_name,
                      const csilk_json_t* args_json)
{
    ai_policy_decision_t* decision =
        ai_policy_evaluate(user_id, 0, tool_name, args_json, AI_RISK_NO_OVERRIDE);
    if (!decision || !decision->allowed || decision->requires_confirmation) {
        const char* deny_msg = (decision && decision->reason[0])
                                   ? decision->reason
                                   : ((decision && decision->requires_confirmation)
                                          ? "confirmation required"
                                          : "tool blocked by policy");
        mcp_send_response(c, mcp_req_id(body), NULL, -32003, deny_msg);
        if (decision) {
            ai_policy_decision_free(decision);
        }
        return false;
    }
    ai_policy_decision_free(decision);
    return true;
}

static void
mcp_handle_resources_list(csilk_ctx_t* c, const csilk_json_t* body)
{
    csilk_json_t* result    = csilk_json_object();
    csilk_json_t* resources = csilk_json_array();
    size_t        count     = sizeof(g_mcp_resources) / sizeof(g_mcp_resources[0]);
    for (size_t i = 0; i < count; i++) {
        csilk_json_t* item = csilk_json_object();
        csilk_json_add_string(item, "uri", g_mcp_resources[i].uri);
        csilk_json_add_string(item, "name", g_mcp_resources[i].name);
        csilk_json_add_string(item, "description", g_mcp_resources[i].description);
        csilk_json_add_string(item, "mimeType", g_mcp_resources[i].mime_type);
        csilk_json_add_item(resources, item);
    }
    csilk_json_add_object(result, "resources", resources);
    mcp_send_response(c, mcp_req_id(body), result, 0, NULL);
}

static void
mcp_handle_resources_read(csilk_ctx_t* c, const csilk_json_t* body, int64_t user_id)
{
    csilk_json_t*       params   = mcp_req_params(body);
    const csilk_json_t* uri_json = csilk_json_get(params, "uri");
    const char*         uri      = csilk_json_is_string(uri_json) ? csilk_json_string_value(uri_json) : NULL;
    if (!uri || !uri[0]) {
        csilk_json_free(params);
        mcp_send_response(c, mcp_req_id(body), NULL, -32602, "missing resource uri");
        return;
    }

    const mcp_resource_def_t* target = NULL;
    size_t                    count  = sizeof(g_mcp_resources) / sizeof(g_mcp_resources[0]);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(g_mcp_resources[i].uri, uri) == 0) {
            target = &g_mcp_resources[i];
            break;
        }
    }
    if (!target) {
        csilk_json_free(params);
        mcp_send_response(c, mcp_req_id(body), NULL, -32602, "unknown resource uri");
        return;
    }

    csilk_json_t* empty_args = csilk_json_object();
    if (!mcp_check_tool_policy(c, body, user_id, target->tool_name, empty_args)) {
        csilk_json_free(empty_args);
        csilk_json_free(params);
        return;
    }

    char*         result_str = ai_tools_execute_parsed(db_get_pool(), user_id, 0, empty_args, target->tool_name);
    csilk_json_t* result     = csilk_json_object();
    csilk_json_t* contents   = csilk_json_array();
    csilk_json_t* item       = csilk_json_object();
    csilk_json_add_string(item, "uri", target->uri);
    csilk_json_add_string(item, "mimeType", target->mime_type);
    csilk_json_add_string(item, "text", result_str ? result_str : "{}");
    csilk_json_add_item(contents, item);
    csilk_json_add_object(result, "contents", contents);

    free(result_str);
    csilk_json_free(empty_args);
    csilk_json_free(params);
    mcp_send_response(c, mcp_req_id(body), result, 0, NULL);
}

static void
mcp_handle_prompts_list(csilk_ctx_t* c, const csilk_json_t* body)
{
    csilk_json_t* result  = csilk_json_object();
    csilk_json_t* prompts = csilk_json_array();
    size_t        count   = sizeof(g_mcp_prompts) / sizeof(g_mcp_prompts[0]);
    for (size_t i = 0; i < count; i++) {
        csilk_json_t* item = csilk_json_object();
        csilk_json_add_string(item, "name", g_mcp_prompts[i].name);
        csilk_json_add_string(item, "description", g_mcp_prompts[i].description);

        csilk_json_t* args = csilk_json_array();
        csilk_json_t* arg  = csilk_json_object();
        csilk_json_add_string(arg, "name", g_mcp_prompts[i].arg_name);
        csilk_json_add_string(arg, "description", g_mcp_prompts[i].arg_description);
        csilk_json_add_bool(arg, "required", false);
        csilk_json_add_item(args, arg);
        csilk_json_add_object(item, "arguments", args);

        csilk_json_add_item(prompts, item);
    }
    csilk_json_add_object(result, "prompts", prompts);
    mcp_send_response(c, mcp_req_id(body), result, 0, NULL);
}

static void
mcp_handle_prompts_get(csilk_ctx_t* c, const csilk_json_t* body)
{
    csilk_json_t*       params    = mcp_req_params(body);
    const csilk_json_t* name_json = csilk_json_get(params, "name");
    const char*         name      = csilk_json_is_string(name_json) ? csilk_json_string_value(name_json) : NULL;
    if (!name || !name[0]) {
        csilk_json_free(params);
        mcp_send_response(c, mcp_req_id(body), NULL, -32602, "missing prompt name");
        return;
    }

    const mcp_prompt_def_t* target = NULL;
    size_t                  count  = sizeof(g_mcp_prompts) / sizeof(g_mcp_prompts[0]);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(g_mcp_prompts[i].name, name) == 0) {
            target = &g_mcp_prompts[i];
            break;
        }
    }
    if (!target) {
        csilk_json_free(params);
        mcp_send_response(c, mcp_req_id(body), NULL, -32602, "unknown prompt");
        return;
    }

    const csilk_json_t* args_obj = csilk_json_get(params, "arguments");
    const csilk_json_t* arg_json = args_obj ? csilk_json_get(args_obj, target->arg_name) : NULL;
    const char* arg_val = (arg_json && csilk_json_is_string(arg_json) && csilk_json_string_value(arg_json)[0])
                              ? csilk_json_string_value(arg_json)
                              : target->default_arg;

    char prompt_text[1024];
    snprintf(prompt_text, sizeof(prompt_text), target->template_fmt, arg_val);

    csilk_json_t* result   = csilk_json_object();
    csilk_json_t* messages = csilk_json_array();
    csilk_json_t* msg      = csilk_json_object();
    csilk_json_t* content  = csilk_json_object();
    csilk_json_add_string(content, "type", "text");
    csilk_json_add_string(content, "text", prompt_text);
    csilk_json_add_string(msg, "role", "user");
    csilk_json_add_object(msg, "content", content);
    csilk_json_add_item(messages, msg);

    csilk_json_add_string(result, "description", target->description);
    csilk_json_add_object(result, "messages", messages);

    csilk_json_free(params);
    mcp_send_response(c, mcp_req_id(body), result, 0, NULL);
}

/* tools/list：枚举内置 ai_tool_t 注册表 */
static void
mcp_handle_tools_list(csilk_ctx_t* c, const csilk_json_t* body)
{
    (void)body;
    size_t                 count = 0;
    const csilk_ai_tool_t* defs = ai_tool_get_csilk_definitions(&count);

    csilk_json_t* result = csilk_json_object();
    csilk_json_t* tools = csilk_json_array();
    for (size_t i = 0; i < count; i++) {
        csilk_json_t* t = csilk_json_object();
        csilk_json_add_string(t, "name", defs[i].function.name ? defs[i].function.name : "");
        csilk_json_add_string(
            t, "description", defs[i].function.description ? defs[i].function.description : "");
        /* inputSchema = 工具的 parameters_schema（csilk_json_t*，经 void* 持有）。
           该节点属于静态注册表的 schema 子树；add_object 会夺取所有权，
           故深拷贝入 resp，避免破坏 registry 持有的静态 schema。 */
        csilk_json_t* schema = (csilk_json_t*)defs[i].function.parameters_json;
        csilk_json_add_object(
            t, "inputSchema", schema ? csilk_json_copy(schema) : csilk_json_object());
        csilk_json_add_item(tools, t);
    }
    csilk_json_add_object(result, "tools", tools);

    mcp_send_response(c, mcp_req_id(body), result, 0, NULL);
}

/* tools/call：取 params.name/arguments → ai_tools_execute_parsed → 包 content */
static void
mcp_handle_tools_call(csilk_ctx_t* c, const csilk_json_t* body, int64_t user_id)
{
    csilk_json_t* params = mcp_req_params(body);

    const csilk_json_t* name_json = csilk_json_get(params, "name");
    const char* name = csilk_json_is_string(name_json) ? csilk_json_string_value(name_json) : NULL;
    if (!name || !name[0]) {
        csilk_json_free(params);
        mcp_send_response(c, mcp_req_id(body), NULL, -32602, "missing tool name in params");
        return;
    }

    /* arguments 为 params.arguments（csilk_json_t*，缺省 {}） */
    const csilk_json_t* args = csilk_json_get(params, "arguments");
    csilk_json_t* args_json = args ? csilk_json_copy((csilk_json_t*)args) : csilk_json_object();

    /* 在执行前做 schema 校验（与内置 dispatcher 的 step 3 一致）：
       未知工具或内部专用工具（internal_only）→ -32602 unknown tool；
       必填/类型不符 → -32602 + 校验器消息。 */
    const ai_tool_t* tool = ai_tool_find(name);
    if (!tool || tool->internal_only) {
        csilk_json_free(args_json);
        csilk_json_free(params);
        mcp_send_response(c, mcp_req_id(body), NULL, -32602, "unknown tool");
        return;
    }
    char verr[256] = {0};
    if (ai_tool_validate_args(tool->parameters_schema, args_json, verr, sizeof(verr)) != 0) {
        csilk_json_free(args_json);
        csilk_json_free(params);
        mcp_send_response(c, mcp_req_id(body), NULL, -32602, verr[0] ? verr : "invalid arguments");
        return;
    }

    if (!mcp_check_tool_policy(c, body, user_id, name, args_json)) {
        csilk_json_free(args_json);
        csilk_json_free(params);
        return;
    }

    char* result_str = ai_tools_execute_parsed(db_get_pool(), user_id, 0, args_json, name);

    csilk_json_t* result = csilk_json_object();
    bool          is_err = (!result_str || ai_tool_result_is_error(result_str));
    csilk_json_add_bool(result, "isError", is_err);

    csilk_json_t* content = csilk_json_array();
    csilk_json_t* text_obj = csilk_json_object();
    csilk_json_add_string(text_obj, "type", "text");
    csilk_json_add_string(
        text_obj, "text", result_str ? result_str : "{\"error\":\"tool returned null\"}");
    csilk_json_add_item(content, text_obj);
    csilk_json_add_object(result, "content", content);

    free(result_str);
    csilk_json_free(args_json);
    csilk_json_free(params);

    mcp_send_response(c, mcp_req_id(body), result, 0, NULL);
}

/* POST /mcp — JSON-RPC 2.0 端点（streamable-HTTP transport） */
void
mcp_endpoint_handler(csilk_ctx_t* c)
{
    int64_t user_id = jwt_get_user_id(c);
    if (user_id < 0) {
        /* 未认证：JSON-RPC error -32001（unauthorized），HTTP 仍 200 承载 JSON-RPC 体 */
        csilk_json_t* body = mf_bind_json(c);
        mcp_send_response(c, body ? mcp_req_id(body) : NULL, NULL, -32001, "unauthorized");
        csilk_json_free(body);
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        mcp_send_response(c, NULL, NULL, -32700, "invalid JSON-RPC body");
        return;
    }

    const char* method = mcp_req_method(body);
    if (!method) {
        mcp_send_response(c, mcp_req_id(body), NULL, -32600, "missing method");
        csilk_json_free(body);
        return;
    }

    if (strcmp(method, "initialize") == 0) {
        mcp_handle_initialize(c, body);
    } else if (strncmp(method, "notifications/", 14) == 0 ||
               (mcp_req_id(body) == NULL && strcmp(method, "ping") != 0)) {
        /* JSON-RPC 2.0 通知帧：服务端不返回错误，正常应答 200 空对象 */
        csilk_json(c, CSILK_STATUS_OK, csilk_json_object());
    } else if (strcmp(method, "tools/list") == 0) {
        mcp_handle_tools_list(c, body);
    } else if (strcmp(method, "tools/call") == 0) {
        mcp_handle_tools_call(c, body, user_id);
    } else if (strcmp(method, "resources/list") == 0) {
        mcp_handle_resources_list(c, body);
    } else if (strcmp(method, "resources/read") == 0) {
        mcp_handle_resources_read(c, body, user_id);
    } else if (strcmp(method, "prompts/list") == 0) {
        mcp_handle_prompts_list(c, body);
    } else if (strcmp(method, "prompts/get") == 0) {
        mcp_handle_prompts_get(c, body);
    } else if (strcmp(method, "ping") == 0) {
        mcp_send_response(c, mcp_req_id(body), csilk_json_object(), 0, NULL);
    } else {
        mcp_send_response(c, mcp_req_id(body), NULL, -32601, "method not found");
    }
    csilk_json_free(body);
}

void
register_mcp_server_routes(csilk_app_t* app)
{
    csilk_app_post_ext(app,
                       "/mcp",
                       mcp_endpoint_handler,
                       NULL,
                       NULL,
                       "MCP Server",
                       "streamable-HTTP JSON-RPC 2.0 endpoint");
}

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

/* Get the method string from the JSON-RPC request body; NULL if missing */
static const char*
mcp_req_method(const csilk_json_t* body)
{
    const csilk_json_t* m = csilk_json_get(body, "method");
    if (csilk_json_is_string(m)) {
        return csilk_json_string_value(m);
    }
    return NULL;
}

/* Get top-level "id" of the JSON-RPC body (a JSON value: number/string/null); NULL if missing */
static const csilk_json_t*
mcp_req_id(const csilk_json_t* body)
{
    return csilk_json_get(body, "id");
}

/* Get the "params" object of the JSON-RPC body; returns an empty object if missing (caller frees) */
static csilk_json_t*
mcp_req_params(const csilk_json_t* body)
{
    const csilk_json_t* p = csilk_json_get(body, "params");
    return p ? csilk_json_copy(p) : csilk_json_object();
}

/* Assemble and write a JSON-RPC success/error response (ownership transferred to csilk_json, do not free) */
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
        /* id points into the request body subtree (owned by body); add_object takes ownership of the node,
           so deep-copy it into resp first to avoid use-after-free after body is released. */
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

/* initialize: reply with server capability declaration */
static void
mcp_handle_initialize(csilk_ctx_t* c, const csilk_json_t* body)
{
    (void)body;
    csilk_json_t* result = csilk_json_object();
    csilk_json_add_string(result, "protocolVersion", "2024-11-05");

    csilk_json_t* server_info = csilk_json_object();
    csilk_json_add_string(server_info, "name", "pico-agent");
    csilk_json_add_string(server_info, "version", "1.0.0");
    csilk_json_add_object(result, "serverInfo", server_info);

    csilk_json_t* caps = csilk_json_object();
    csilk_json_add_object(caps, "tools", csilk_json_object());
    csilk_json_add_object(result, "capabilities", caps);

    mcp_send_response(c, mcp_req_id(body), result, 0, NULL);
}

/* Shared AI policy evaluation: intercept unauthorized or confirmation-required tool calls and send -32003 directly */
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

/* tools/list: enumerate the built-in ai_tool_t registry */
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
        /* inputSchema = the tool's parameters_schema (csilk_json_t*, held via void*).
           This node belongs to the static registry's schema subtree; add_object takes ownership,
           so deep-copy it into resp to avoid corrupting the registry's static schema. */
        csilk_json_t* schema = (csilk_json_t*)defs[i].function.parameters_json;
        csilk_json_add_object(
            t, "inputSchema", schema ? csilk_json_copy(schema) : csilk_json_object());
        csilk_json_add_item(tools, t);
    }
    csilk_json_add_object(result, "tools", tools);

    mcp_send_response(c, mcp_req_id(body), result, 0, NULL);
}

/* tools/call: take params.name/arguments -> ai_tools_execute_parsed -> wrap content */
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

    /* arguments is params.arguments (csilk_json_t*, defaults to {}) */
    const csilk_json_t* args = csilk_json_get(params, "arguments");
    csilk_json_t* args_json = args ? csilk_json_copy((csilk_json_t*)args) : csilk_json_object();

    /* Perform schema validation before execution (same as built-in dispatcher step 3):
       unknown tool or internal-only tool (internal_only) -> -32602 unknown tool;
       missing required/invalid type -> -32602 + validator message. */
    const ai_tool_t* tool = ai_tool_find(name);
    if (!tool || tool->internal_only) {
        csilk_json_free(args_json);
        csilk_json_free(params);
        mcp_send_response(c, mcp_req_id(body), NULL, -32602, "unknown tool");
        return;
    }
    /* Remote/local MCP surface parity with tools/list: coding tools are local
       host tools (AGENTS.md §2) and alias-only tools are dispatch compatibility
       shims omitted from schemas. Reject both here, before arg validation or
       policy evaluation, so a crafted tools/call cannot reach host execution
       paths or leak tool existence through validation error messages. */
    if (tool->is_coding_tool || tool->alias_only) {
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

/* POST /mcp - JSON-RPC 2.0 endpoint (streamable-HTTP transport) */
void
mcp_endpoint_handler(csilk_ctx_t* c)
{
    int64_t user_id = jwt_get_user_id(c);
    if (user_id < 0) {
        /* Unauthenticated: JSON-RPC error -32001 (unauthorized), HTTP still 200 carrying the JSON-RPC body */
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
        /* JSON-RPC 2.0 notification frame: server returns no error, normally replies 200 with empty object */
        csilk_json(c, CSILK_STATUS_OK, csilk_json_object());
    } else if (strcmp(method, "tools/list") == 0) {
        mcp_handle_tools_list(c, body);
    } else if (strcmp(method, "tools/call") == 0) {
        mcp_handle_tools_call(c, body, user_id);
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

#include "cli/app_server/app_server_priv.h"
#include "cli/exec/coding_cli.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/model/vision.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/web_search_tool.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void
app_srv_handle_mcp_list(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    coding_local_mcp_server_info_t items[32];
    size_t                         cnt = coding_local_mcp_list_servers(ws_copy, items, 32);
    csilk_json_t*                  arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", items[i].name);
        csilk_json_add_string(o, "transport", items[i].transport);
        csilk_json_add_string(o, "target", items[i].target);
        csilk_json_add_bool(o, "enabled", items[i].enabled);
        csilk_json_add_number(o, "timeout_ms", (double)items[i].timeout_ms);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "servers", arr);
    app_srv_send_result_with_id(srv, id_node, res);
}

csilk_json_t*
app_srv_build_mcp_servers_array(const char* ws)
{
    coding_local_mcp_server_info_t items[32];
    size_t n = coding_local_mcp_list_servers(ws, items, 32);
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", items[i].name);
        csilk_json_add_string(o, "transport", items[i].transport);
        csilk_json_add_string(o, "target", items[i].target);
        csilk_json_add_bool(o, "enabled", items[i].enabled);
        csilk_json_add_int(o, "timeout_ms", items[i].timeout_ms);
        csilk_json_array_append(arr, o);
    }
    return arr;
}

void
app_srv_handle_mcp_add(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    if (srv->sandbox == AI_SANDBOX_READ_ONLY) {
        app_srv_send_error_with_id(srv, id_node, -32003, "modifying MCP servers is disallowed in read-only sandbox");
        return;
    }
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    const char* url = params ? csilk_json_get_string(params, "url") : NULL;
    const char* cmd = params ? csilk_json_get_string(params, "command") : NULL;
    const char* target = params ? csilk_json_get_string(params, "target") : NULL;
    const char* transport = params ? csilk_json_get_string(params, "transport") : NULL;
    bool is_http = (transport && strcasecmp(transport, "http") == 0) || (url && url[0]);
    const char* eff_target = is_http ? ((url && url[0]) ? url : target)
                                     : ((cmd && cmd[0]) ? cmd : target);
    if (!name || !name[0] || !eff_target || !eff_target[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "params.name and target/command/url are required");
        return;
    }
    const char* args_list[32];
    size_t      arg_cnt = 0;
    const csilk_json_t* args_arr = params ? csilk_json_get_array(params, "args") : NULL;
    if (args_arr && csilk_json_is_array(args_arr)) {
        size_t an = csilk_json_array_size(args_arr);
        for (size_t i = 0; i < an && arg_cnt < 32; i++) {
            const char* as = csilk_json_string_value(csilk_json_array_get(args_arr, i));
            if (as) args_list[arg_cnt++] = as;
        }
    }
    int timeout_ms = params ? (int)csilk_json_as_int64(csilk_json_get(params, "timeout_ms"), 15000) : 15000;
    char err_buf[256] = {0};
    if (coding_local_mcp_add_server_ex(name,
                                       eff_target,
                                       arg_cnt > 0 ? args_list : NULL,
                                       arg_cnt,
                                       is_http,
                                       NULL,
                                       0,
                                       NULL,
                                       0,
                                       timeout_ms > 0 ? timeout_ms : 15000,
                                       err_buf,
                                       sizeof(err_buf)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32000, err_buf[0] ? err_buf : "failed to add MCP server");
        return;
    }
    char ws[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_array(res, "servers", app_srv_build_mcp_servers_array(ws));
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_mcp_remove(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    if (srv->sandbox == AI_SANDBOX_READ_ONLY) {
        app_srv_send_error_with_id(srv, id_node, -32003, "modifying MCP servers is disallowed in read-only sandbox");
        return;
    }
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!name || !name[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "params.name is required");
        return;
    }
    char err_buf[256] = {0};
    if (coding_local_mcp_remove_server(name, err_buf, sizeof(err_buf)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32000, err_buf[0] ? err_buf : "failed to remove MCP server");
        return;
    }
    char ws[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_array(res, "servers", app_srv_build_mcp_servers_array(ws));
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_mcp_toggle(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    if (srv->sandbox == AI_SANDBOX_READ_ONLY) {
        app_srv_send_error_with_id(srv, id_node, -32003, "modifying MCP servers is disallowed in read-only sandbox");
        return;
    }
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!name || !name[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "name is required");
        return;
    }
    bool enabled = params ? csilk_json_as_bool(csilk_json_get(params, "enabled"), true) : true;
    char err[256] = {0};
    if (coding_local_mcp_set_enabled(name, enabled, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32004, err[0] ? err : "failed to toggle MCP server");
        return;
    }
    app_srv_handle_mcp_list(srv, id_node);
}

void
app_srv_handle_mcp_test(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!name || !name[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "name is required");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    size_t        tcnt = 0;
    char          err[256] = {0};
    bool          ok = (coding_local_mcp_test_server(ws_copy, name, &tcnt, err, sizeof(err)) == 0);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", ok);
    csilk_json_add_int(res, "tool_count", (int64_t)tcnt);
    csilk_json_add_string(res, "error", ok ? "" : (err[0] ? err : "connection failed"));
    app_srv_send_result_with_id(srv, id_node, res);
}

csilk_json_t*
app_subagent_info_json(const coding_subagent_info_t* info)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "agent_id", info->agent_id);
    csilk_json_add_string(o, "role", info->role);
    csilk_json_add_string(o, "status", coding_subagent_status_to_string(info->status));
    csilk_json_add_string(o, "mode", ai_sandbox_mode_to_string(info->sandbox_mode));
    csilk_json_add_string(o, "task_preview", info->task_preview);
    csilk_json_add_string(o, "model", info->model_name);
    csilk_json_add_string(o, "current_tool", info->current_tool);
    csilk_json_add_int(o, "depth", info->depth);
    csilk_json_add_int(o, "max_turns", info->max_turns);
    csilk_json_add_int(o, "turns_completed", info->turns_completed);
    csilk_json_add_int(o, "iterations", info->iterations_done);
    csilk_json_add_int(o, "tool_calls", info->tool_calls_count);
    csilk_json_add_int(o, "total_tokens", info->total_tokens);
    csilk_json_add_string(o, "error", info->error);
    csilk_json_add_bool(o, "downgraded", info->downgraded);
    csilk_json_add_bool(o, "auto_routed_role", info->auto_routed_role);
    csilk_json_add_int(o, "started_at", info->started_at);
    csilk_json_add_int(o, "finished_at", info->finished_at);
    return o;
}

csilk_json_t*
app_subagent_defs_json(const char* ws)
{
    coding_subagent_def_t defs[32];
    size_t                dn = coding_subagent_discover_defs(ws, defs, 32);
    csilk_json_t*         arr = csilk_json_array();
    for (size_t i = 0; i < dn; i++) {
        csilk_json_t* d = csilk_json_object();
        csilk_json_add_string(d, "name", defs[i].name);
        csilk_json_add_string(d, "source", defs[i].source);
        csilk_json_add_string(d, "mode", ai_sandbox_mode_to_string(defs[i].mode));
        csilk_json_add_string(d, "description", defs[i].description);
        csilk_json_add_string(d, "when_to_use", defs[i].when_to_use);
        csilk_json_add_string(d, "triggers", defs[i].triggers);
        csilk_json_add_bool(d, "auto_invoke", defs[i].auto_invoke);
        csilk_json_add_string(d, "tools", defs[i].tools);
        csilk_json_add_string(d, "model", defs[i].model);
        csilk_json_add_int(d, "max_turns", defs[i].max_turns);
        csilk_json_array_append(arr, d);
    }
    return arr;
}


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

static csilk_json_t*
build_mcp_servers_array(const char* ws)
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
    csilk_json_add_array(res, "servers", build_mcp_servers_array(ws));
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_mcp_remove(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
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
    csilk_json_add_array(res, "servers", build_mcp_servers_array(ws));
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_mcp_toggle(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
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

static csilk_json_t*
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

static csilk_json_t*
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

void
app_srv_on_subagent_event(const char*                   event_type,
                      const coding_subagent_info_t* info,
                      const char*                   detail,
                      void*                         udata)
{
    app_server_t* srv = (app_server_t*)udata;
    if (!srv || !event_type || !info) {
        return;
    }
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "event", event_type);
    csilk_json_add_string(p, "agent_id", info->agent_id);
    csilk_json_add_string(p, "role", info->role);
    csilk_json_add_string(p, "status", coding_subagent_status_to_string(info->status));
    csilk_json_add_string(p, "tool", info->current_tool);
    csilk_json_add_string(p, "detail", detail ? detail : "");
    csilk_json_add_int(p, "turns_completed", info->turns_completed);
    csilk_json_add_int(p, "iterations", info->iterations_done);
    csilk_json_add_int(p, "tool_calls", info->tool_calls_count);
    csilk_json_add_int(p, "total_tokens", info->total_tokens);
    app_srv_send_notification(srv, "subagent/event", p);
}

void
app_srv_handle_subagent_list(app_server_t* srv, const csilk_json_t* id_node)
{
    char ws[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    coding_subagent_info_t infos[CODING_SUBAGENT_MAX_SLOTS];
    size_t                 n = coding_subagent_list(infos, CODING_SUBAGENT_MAX_SLOTS);
    csilk_json_t*          arr = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        csilk_json_array_append(arr, app_subagent_info_json(&infos[i]));
    }
    int max_c = 0, max_d = 0, def_t = 0;
    coding_subagent_get_limits(&max_c, &max_d, &def_t);
    const char* auto_mode_s =
        coding_subagent_auto_mode_to_string(coding_subagent_get_auto_mode());
    csilk_json_t* lim = csilk_json_object();
    csilk_json_add_int(lim, "max_concurrent", max_c);
    csilk_json_add_int(lim, "max_depth", max_d);
    csilk_json_add_int(lim, "default_max_turns", def_t);
    csilk_json_add_string(lim, "auto_mode", auto_mode_s);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "agents", arr);
    csilk_json_add_array(res, "defs", app_subagent_defs_json(ws));
    csilk_json_add_object(res, "limits", lim);
    csilk_json_add_string(res, "auto_mode", auto_mode_s);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_subagent_route(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* task = params ? csilk_json_get_string(params, "task") : NULL;
    if (!task || !task[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "task is required");
        return;
    }
    const char* req_am = params ? csilk_json_get_string(params, "auto_mode") : NULL;
    if (req_am && req_am[0] && !coding_subagent_auto_mode_is_valid(req_am)) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid auto_mode (expected off|auto|aggressive)");
        return;
    }

    char                 ws[PATH_MAX];
    char                 am_copy[16];
    ai_sandbox_mode_t    sb;
    ai_approval_policy_t ap;
    size_t               hcnt = 0;
    size_t               est_tok = 0;
    int                  cw = 0;
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    snprintf(am_copy,
             sizeof(am_copy),
             "%s",
             srv->coding_cfg.has_subagent_auto_mode ? srv->coding_cfg.subagent_auto_mode : "auto");
    sb = srv->sandbox;
    ap = srv->approval;
    hcnt = srv->history ? csilk_json_array_size(srv->history) : 0;
    est_tok = srv->history ? coding_compact_estimate_history_tokens(srv->history) : 0;
    cw = coding_compact_resolve_context_window_for_model(
        srv->coding_cfg.context_window, srv->coding_cfg.model);
    pthread_mutex_unlock(&srv->state_lock);

    coding_subagent_auto_mode_t eff_auto =
        (req_am && req_am[0])
            ? coding_subagent_auto_mode_from_string(req_am)
            : coding_subagent_auto_mode_from_string(am_copy);

    coding_subagent_route_input_t rin = {
        .workspace_root = ws,
        .user_prompt = task,
        .parent_sandbox = sb,
        .parent_approval = ap,
        .auto_mode = eff_auto,
        .history_msg_count = hcnt,
        .estimated_context_tokens = est_tok,
        .context_window = cw,
        .subagent_depth = 0,
    };
    coding_subagent_route_t route;
    coding_subagent_route_task(&rin, &route);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "should_delegate", route.should_delegate);
    csilk_json_add_string(res, "strategy", coding_subagent_strategy_to_string(route.strategy));
    csilk_json_add_int(res, "confidence", route.confidence);
    csilk_json_add_string(res, "recommended_role", route.recommended_role);
    csilk_json_add_string(res, "secondary_role", route.secondary_role);
    csilk_json_add_string(res, "recommended_mode", ai_sandbox_mode_to_string(route.recommended_mode));
    csilk_json_add_bool(res, "write_capable", route.write_capable);
    csilk_json_add_bool(res, "fork_context", route.fork_context);
    csilk_json_add_string(res, "matched_signals", route.matched_signals);
    csilk_json_add_string(res, "reason", route.reason);
    csilk_json_add_string(res, "auto_mode", coding_subagent_auto_mode_to_string(eff_auto));
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_subagent_set_auto_mode(app_server_t*       srv,
                              const csilk_json_t* id_node,
                              const csilk_json_t* params)
{
    const char* mode = params ? csilk_json_get_string(params, "mode") : NULL;
    if (!mode || !mode[0] || !coding_subagent_auto_mode_is_valid(mode)) {
        app_srv_send_error_with_id(srv, id_node, -32602, "mode is required (off|auto|aggressive)");
        return;
    }
    bool workspace = params ? csilk_json_as_bool(csilk_json_get(params, "workspace"), false) : false;
    coding_subagent_auto_mode_t parsed = coding_subagent_auto_mode_from_string(mode);
    const char*                 norm = coding_subagent_auto_mode_to_string(parsed);

    char ws[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    char err[256] = {0};
    if (pico_coding_config_set_subagent_auto_mode(norm, workspace, ws, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32000, err[0] ? err : "failed to persist auto_mode");
        return;
    }

    pthread_mutex_lock(&srv->state_lock);
    srv->coding_cfg.has_subagent_auto_mode = true;
    snprintf(srv->coding_cfg.subagent_auto_mode,
             sizeof(srv->coding_cfg.subagent_auto_mode),
             "%s",
             norm);
    pthread_mutex_unlock(&srv->state_lock);
    coding_subagent_set_auto_mode(parsed);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "auto_mode", norm);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_subagent_defs(app_server_t* srv, const csilk_json_t* id_node)
{
    char ws[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "defs", app_subagent_defs_json(ws));
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_subagent_get(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* aid = params ? csilk_json_get_string(params, "agent_id") : NULL;
    if (!aid || !aid[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "agent_id is required");
        return;
    }
    coding_subagent_info_t info;
    char*                  summary = NULL;
    char*                  log = NULL;
    if (coding_subagent_get(aid, &info, &summary, &log) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32004, "agent not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "agent", app_subagent_info_json(&info));
    csilk_json_add_string(res, "summary", summary ? summary : "");
    csilk_json_add_string(res, "log", log ? log : "");
    free(summary);
    free(log);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_subagent_spawn(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* task = params ? csilk_json_get_string(params, "task") : NULL;
    if (!task || !task[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "task is required");
        return;
    }
    char                 ws[PATH_MAX], prov[64], model[128], eff[16];
    char*                extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t               extra_cnt = 0;
    ai_sandbox_mode_t    sb;
    ai_approval_policy_t ap;
    bool                 web_search = false;
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    snprintf(prov, sizeof(prov), "%s", srv->coding_cfg.provider);
    snprintf(model, sizeof(model), "%s", srv->coding_cfg.model);
    snprintf(eff, sizeof(eff), "%s", srv->coding_cfg.reasoning_effort);
    sb = srv->sandbox;
    ap = srv->approval;
    web_search = srv->enable_web_search;
    for (size_t i = 0; i < srv->extra_writable_dir_count && i < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        extra_ptrs[extra_cnt++] = srv->extra_writable_dirs[i];
    }
    pthread_mutex_unlock(&srv->state_lock);

    bool bg = params ? csilk_json_as_bool(csilk_json_get(params, "background"), true) : true;
    int  mt = params ? (int)csilk_json_int_value(csilk_json_get(params, "max_turns")) : 0;
    const char* req_model = params ? csilk_json_get_string(params, "model") : NULL;
    const char* req_eff = params ? csilk_json_get_string(params, "reasoning_effort") : NULL;

    coding_subagent_spawn_opts_t opts = {
        .user_id = 1,
        .task = task,
        .role = params ? csilk_json_get_string(params, "role") : NULL,
        .mode = params ? csilk_json_get_string(params, "mode") : NULL,
        .workspace_root = ws,
        .cwd = params ? csilk_json_get_string(params, "cwd") : NULL,
        .extra_writable_dirs = extra_cnt > 0 ? (const char* const*)extra_ptrs : NULL,
        .extra_writable_dir_count = extra_cnt,
        .parent_sandbox = sb,
        .parent_approval = ap,
        .max_turns = mt,
        .provider_id = prov,
        .model_name = req_model,
        .parent_model_name = model,
        .reasoning_effort = (req_eff && req_eff[0]) ? req_eff : eff,
        .enable_web_search = web_search,
        .background = bg,
    };
    coding_subagent_info_t info;
    char*                  summary = NULL;
    char                   err[256] = {0};
    if (coding_subagent_spawn(&opts, &info, bg ? NULL : &summary, err, sizeof(err)) != 0) {
        free(summary);
        app_srv_send_error_with_id(srv, id_node, -32000, err[0] ? err : "failed to spawn subagent");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "agent", app_subagent_info_json(&info));
    if (summary) {
        csilk_json_add_string(res, "summary", summary);
        free(summary);
    }
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_subagent_send(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* aid = params ? csilk_json_get_string(params, "agent_id") : NULL;
    const char* msg = params ? csilk_json_get_string(params, "message") : NULL;
    if (!aid || !aid[0] || !msg || !msg[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "agent_id and message are required");
        return;
    }
    bool wait = params ? csilk_json_as_bool(csilk_json_get(params, "wait"), false) : false;
    int  to_ms = params ? (int)csilk_json_int_value(csilk_json_get(params, "timeout_ms")) : 0;
    coding_subagent_info_t info;
    char*                  summary = NULL;
    bool                   steered = false;
    char                   err[256] = {0};
    if (coding_subagent_send(
            aid, msg, wait, to_ms, &info, wait ? &summary : NULL, &steered, err, sizeof(err)) != 0) {
        free(summary);
        app_srv_send_error_with_id(srv, id_node, -32004, err[0] ? err : "failed to send to subagent");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "steered", steered);
    csilk_json_add_object(res, "agent", app_subagent_info_json(&info));
    if (summary) {
        csilk_json_add_string(res, "summary", summary);
        free(summary);
    }
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_subagent_cancel(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* aid = params ? csilk_json_get_string(params, "agent_id") : NULL;
    if (!aid || !aid[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "agent_id is required");
        return;
    }
    char err[256] = {0};
    if (coding_subagent_cancel(aid, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32004, err[0] ? err : "agent not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "agent_id", aid);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_subagent_close(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* aid = params ? csilk_json_get_string(params, "agent_id") : NULL;
    if (!aid || !aid[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "agent_id is required");
        return;
    }
    char err[256] = {0};
    if (coding_subagent_close(aid, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32004, err[0] ? err : "agent not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "agent_id", aid);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_mcp_resources(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* server = params ? csilk_json_get_string(params, "server") : NULL;
    char        ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    char  err_buf[256] = {0};
    char* raw = coding_local_mcp_list_resources(ws_copy, server, err_buf, sizeof(err_buf));
    if (!raw) {
        app_srv_send_error_with_id(srv, id_node, -32005, err_buf[0] ? err_buf : "failed to list MCP resources");
        return;
    }
    csilk_json_t* parsed = csilk_json_parse(raw);
    free(raw);
    app_srv_send_result_with_id(srv, id_node, parsed ? parsed : csilk_json_object());
}

void
app_srv_handle_mcp_read_resource(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* server = params ? csilk_json_get_string(params, "server") : NULL;
    const char* uri = params ? csilk_json_get_string(params, "uri") : NULL;
    if (!server || !server[0] || !uri || !uri[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "server and uri are required");
        return;
    }
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    char  err_buf[256] = {0};
    char* raw = coding_local_mcp_read_resource(ws_copy, server, uri, err_buf, sizeof(err_buf));
    if (!raw) {
        app_srv_send_error_with_id(srv, id_node, -32005, err_buf[0] ? err_buf : "failed to read MCP resource");
        return;
    }
    csilk_json_t* parsed = csilk_json_parse(raw);
    free(raw);
    app_srv_send_result_with_id(srv, id_node, parsed ? parsed : csilk_json_object());
}

void
app_srv_handle_mcp_server_tool_call(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char*         server = params ? csilk_json_get_string(params, "server") : NULL;
    const char*         tool = params ? csilk_json_get_string(params, "tool") : NULL;
    const csilk_json_t* args = params ? csilk_json_get(params, "arguments") : NULL;
    if (!server || !server[0] || !tool || !tool[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "server and tool are required");
        return;
    }
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    bool  is_err = false;
    char  err_buf[512] = {0};
    char* raw = coding_local_mcp_call_server_tool(
        ws_copy, server, tool, args, &srv->turn_cancel, &is_err, err_buf, sizeof(err_buf));
    if (!raw) {
        csilk_json_t* res = csilk_json_object();
        csilk_json_t* content = csilk_json_array();
        csilk_json_t* item = csilk_json_object();
        csilk_json_add_string(item, "type", "text");
        csilk_json_add_string(item, "text", err_buf[0] ? err_buf : "MCP tool call failed");
        csilk_json_array_append(content, item);
        csilk_json_add_array(res, "content", content);
        csilk_json_add_bool(res, "isError", true);
        app_srv_send_result_with_id(srv, id_node, res);
        return;
    }
    csilk_json_t* parsed = csilk_json_parse(raw);
    if (parsed && csilk_json_is_object(parsed)) {
        if (!csilk_json_get(parsed, "content")) {
            csilk_json_t* wrap = csilk_json_object();
            csilk_json_t* content = csilk_json_array();
            csilk_json_t* item = csilk_json_object();
            csilk_json_add_string(item, "type", "text");
            csilk_json_add_string(item, "text", raw);
            csilk_json_array_append(content, item);
            csilk_json_add_array(wrap, "content", content);
            csilk_json_add_object(wrap, "structuredContent", parsed);
            csilk_json_add_bool(wrap, "isError", is_err);
            app_srv_send_result_with_id(srv, id_node, wrap);
        } else if (!csilk_json_get(parsed, "isError")) {
            csilk_json_t* mut = csilk_json_copy(parsed);
            csilk_json_free(parsed);
            if (!mut) {
                mut = csilk_json_object();
                csilk_json_add_array(mut, "content", csilk_json_array());
            }
            csilk_json_add_bool(mut, "isError", is_err);
            app_srv_send_result_with_id(srv, id_node, mut);
        } else {
            app_srv_send_result_with_id(srv, id_node, parsed);
        }
    } else {
        csilk_json_free(parsed);
        csilk_json_t* res = csilk_json_object();
        csilk_json_t* content = csilk_json_array();
        csilk_json_t* item = csilk_json_object();
        csilk_json_add_string(item, "type", "text");
        csilk_json_add_string(item, "text", raw);
        csilk_json_array_append(content, item);
        csilk_json_add_array(res, "content", content);
        csilk_json_add_bool(res, "isError", is_err);
        app_srv_send_result_with_id(srv, id_node, res);
    }
    free(raw);
}

void
app_srv_handle_mcp_server_resource_read(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* server = params ? csilk_json_get_string(params, "server") : NULL;
    const char* uri = params ? csilk_json_get_string(params, "uri") : NULL;
    const char* origin_id = params ? csilk_json_get_string(params, "originCallId") : NULL;
    if (!server || !server[0] || !uri || !uri[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "server and uri are required");
        return;
    }
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    char  err_buf[256] = {0};
    char* raw = coding_local_mcp_read_resource(ws_copy, server, uri, err_buf, sizeof(err_buf));
    if (!raw) {
        app_srv_send_error_with_id(srv, id_node, -32005, err_buf[0] ? err_buf : "failed to read MCP resource");
        return;
    }
    csilk_json_t* parsed = csilk_json_parse(raw);
    free(raw);
    csilk_json_t* res = csilk_json_object();
    const csilk_json_t* inner = parsed ? csilk_json_get_object(parsed, "result") : NULL;
    const csilk_json_t* contents = inner ? csilk_json_get_array(inner, "contents")
                                         : (parsed ? csilk_json_get_array(parsed, "contents") : NULL);
    csilk_json_add_array(res, "contents", contents ? csilk_json_copy((csilk_json_t*)contents) : csilk_json_array());
    if (origin_id && origin_id[0]) {
        csilk_json_add_string(res, "originCallId", origin_id);
    }
    csilk_json_free(parsed);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_mcp_server_status_list(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    (void)params;
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    coding_local_mcp_status_t stats[32];
    size_t                    n = coding_local_mcp_get_status_list(ws_copy, stats, 32);
    csilk_json_t*             data = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", stats[i].name);
        csilk_json_add_string(o, "transport", stats[i].transport);
        csilk_json_add_bool(o, "enabled", stats[i].enabled);
        csilk_json_add_bool(o, "lazyStartup", stats[i].lazy_startup);
        csilk_json_add_string(o, "startupState", stats[i].startup_state);
        csilk_json_add_string(o, "authStatus", stats[i].auth_status);
        csilk_json_add_int(o, "toolCount", (int64_t)stats[i].tool_count);
        csilk_json_add_object(o, "tools", csilk_json_object());
        csilk_json_add_array(o, "resources", csilk_json_array());
        csilk_json_add_array(o, "resourceTemplates", csilk_json_array());
        if (stats[i].last_error[0]) {
            csilk_json_add_string(o, "error", stats[i].last_error);
        }
        csilk_json_array_append(data, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "data", data);
    csilk_json_add_null(res, "nextCursor");
    app_srv_send_result_with_id(srv, id_node, res);
}

typedef struct {
    app_server_t*               srv;
    coding_mcp_oauth_pending_t* pending;
    char                        name[128];
    char                        login_id[64];
    char                        thread_id[64];
    int                         timeout_sec;
} oauth_login_job_t;

static void*
oauth_login_worker(void* arg)
{
    oauth_login_job_t* j = (oauth_login_job_t*)arg;
    char               err[256] = {0};
    int                rc = coding_local_mcp_oauth_await_login(j->pending, j->timeout_sec, err, sizeof(err));
    coding_local_mcp_oauth_pending_free(j->pending);

    csilk_json_t* notif = csilk_json_object();
    csilk_json_add_string(notif, "name", j->name);
    csilk_json_add_bool(notif, "success", rc == 0);
    csilk_json_add_string(notif, "loginId", j->login_id);
    if (j->thread_id[0]) {
        csilk_json_add_string(notif, "threadId", j->thread_id);
    }
    if (rc != 0) {
        csilk_json_add_string(notif, "error", err[0] ? err : "OAuth login failed");
    }
    app_srv_send_notification(j->srv, "mcpServer/oauthLogin/completed", notif);

    pthread_mutex_lock(&j->srv->state_lock);
    j->srv->active_rpc_workers--;
    pthread_cond_broadcast(&j->srv->rpc_workers_cond);
    pthread_mutex_unlock(&j->srv->state_lock);
    free(j);
    return NULL;
}

void
app_srv_handle_mcp_server_oauth_login(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!name || !name[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "name is required");
        return;
    }
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    const char* creg = params ? csilk_json_get_string(params, "clientRegistration") : NULL;
    int         tsec = params ? (int)csilk_json_as_int64(csilk_json_get(params, "timeoutSecs"), 120) : 120;
    char        scopes[256] = {0};
    const csilk_json_t* sarr = params ? csilk_json_get_array(params, "scopes") : NULL;
    if (sarr && csilk_json_is_array(sarr)) {
        size_t pos = 0;
        size_t sn = csilk_json_array_size(sarr);
        for (size_t i = 0; i < sn && pos + 2 < sizeof(scopes); i++) {
            const char* sp = csilk_json_string_value(csilk_json_array_get(sarr, i));
            if (sp && sp[0]) {
                pos += (size_t)snprintf(scopes + pos, sizeof(scopes) - pos, "%s%s", pos ? " " : "", sp);
            }
        }
    }

    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    char auth_url[2048] = {0};
    char login_id[64] = {0};
    char err_buf[256] = {0};
    coding_mcp_oauth_pending_t* pending = NULL;
    if (coding_local_mcp_oauth_start_login(ws_copy,
                                           name,
                                           scopes[0] ? scopes : NULL,
                                           creg,
                                           auth_url,
                                           sizeof(auth_url),
                                           login_id,
                                           sizeof(login_id),
                                           &pending,
                                           err_buf,
                                           sizeof(err_buf)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32005, err_buf[0] ? err_buf : "failed to start OAuth login");
        return;
    }

    oauth_login_job_t* job = (oauth_login_job_t*)calloc(1, sizeof(*job));
    if (!job) {
        coding_local_mcp_oauth_pending_free(pending);
        app_srv_send_error_with_id(srv, id_node, -32000, "out of memory");
        return;
    }
    job->srv = srv;
    job->pending = pending;
    snprintf(job->name, sizeof(job->name), "%s", name);
    snprintf(job->login_id, sizeof(job->login_id), "%s", login_id);
    if (tid && tid[0]) snprintf(job->thread_id, sizeof(job->thread_id), "%s", tid);
    job->timeout_sec = (tsec > 0 && tsec <= 600) ? tsec : 120;

    pthread_mutex_lock(&srv->state_lock);
    srv->active_rpc_workers++;
    pthread_t th;
    if (pthread_create(&th, NULL, oauth_login_worker, job) != 0) {
        srv->active_rpc_workers--;
        pthread_mutex_unlock(&srv->state_lock);
        coding_local_mcp_oauth_pending_free(pending);
        free(job);
        app_srv_send_error_with_id(srv, id_node, -32000, "failed to spawn OAuth worker");
        return;
    }
    pthread_detach(th);
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "authorizationUrl", auth_url);
    csilk_json_add_string(res, "loginId", login_id);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_elicitation_respond(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char*         rid = params ? csilk_json_get_string(params, "request_id") : NULL;
    if (!rid || !rid[0]) {
        rid = params ? csilk_json_get_string(params, "requestId") : NULL;
    }
    const char*         action = params ? csilk_json_get_string(params, "action") : NULL;
    const csilk_json_t* content = params ? csilk_json_get(params, "content") : NULL;
    csilk_json_t*       resp = csilk_json_object();
    csilk_json_add_string(resp, "action", (action && action[0]) ? action : "decline");
    if (content) {
        csilk_json_add_object(resp, "content", csilk_json_copy((csilk_json_t*)content));
    }
    char* rstr = csilk_json_serialize(resp, NULL);
    csilk_json_free(resp);

    bool matched = false;
    pthread_mutex_lock(&srv->state_lock);
    if (srv->elicit_active && (!rid || !rid[0] || strcmp(srv->elicit_req_id, rid) == 0)) {
        snprintf(srv->elicit_response_json, sizeof(srv->elicit_response_json), "%s", rstr ? rstr : "{\"action\":\"decline\"}");
        srv->elicit_resolved = true;
        matched = true;
        pthread_cond_broadcast(&srv->approval_cond);
    }
    pthread_mutex_unlock(&srv->state_lock);
    free(rstr);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", matched);
    app_srv_send_result_with_id(srv, id_node, res);
}

int
app_srv_mcp_elicitation_cb(const char* server_name,
                           const char* params_json,
                           char*       out_resp,
                           size_t      out_cap,
                           void*       udata)
{
    app_server_t* srv = (app_server_t*)udata;
    if (!srv || !out_resp || out_cap == 0) {
        return -1;
    }
    pthread_mutex_lock(&srv->state_lock);
    if (srv->shutdown_requested || srv->elicit_active) {
        pthread_mutex_unlock(&srv->state_lock);
        snprintf(out_resp, out_cap, "{\"action\":\"decline\"}");
        return 0;
    }
    srv->elicit_seq++;
    char req_id[64];
    snprintf(req_id, sizeof(req_id), "elicit_%u", srv->elicit_seq);
    srv->elicit_active = true;
    srv->elicit_resolved = false;
    srv->elicit_response_json[0] = '\0';
    snprintf(srv->elicit_req_id, sizeof(srv->elicit_req_id), "%s", req_id);
    char tid_copy[64];
    snprintf(tid_copy, sizeof(tid_copy), "%s", srv->session_id);
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* raw_p = (params_json && params_json[0]) ? csilk_json_parse(params_json) : NULL;
    csilk_json_t* p = (raw_p && csilk_json_is_object(raw_p)) ? csilk_json_copy(raw_p) : csilk_json_object();
    csilk_json_free(raw_p);
    if (!p) {
        p = csilk_json_object();
    }
    csilk_json_replace_object(p, "serverName", csilk_json_string_new(server_name ? server_name : "mcp"));
    csilk_json_replace_object(p, "threadId", csilk_json_string_new(tid_copy));
    app_srv_send_server_request(srv, req_id, "mcpServer/elicitation/request", p);

    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 60;

    pthread_mutex_lock(&srv->state_lock);
    while (!srv->elicit_resolved && !srv->shutdown_requested && !srv->turn_cancel) {
        if (pthread_cond_timedwait(&srv->approval_cond, &srv->state_lock, &deadline) == ETIMEDOUT) {
            break;
        }
    }
    if (srv->elicit_resolved && srv->elicit_response_json[0]) {
        snprintf(out_resp, out_cap, "%s", srv->elicit_response_json);
    } else {
        snprintf(out_resp, out_cap, "{\"action\":\"decline\"}");
    }
    srv->elicit_active = false;
    srv->elicit_resolved = false;
    srv->elicit_req_id[0] = '\0';
    pthread_mutex_unlock(&srv->state_lock);
    return 0;
}

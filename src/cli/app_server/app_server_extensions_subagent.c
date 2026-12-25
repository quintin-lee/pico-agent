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
    char extra_copy[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    for (size_t i = 0; i < srv->extra_writable_dir_count && i < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        snprintf(extra_copy[extra_cnt], PATH_MAX, "%s", srv->extra_writable_dirs[i]);
        extra_ptrs[extra_cnt] = extra_copy[extra_cnt];
        extra_cnt++;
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

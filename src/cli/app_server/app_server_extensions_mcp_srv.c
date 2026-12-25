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

void*
oauth_login_worker(void* arg)
{
    oauth_login_job_t* j = (oauth_login_job_t*)arg;
    char               err[256] = {0};
    int                rc = coding_local_mcp_oauth_await_login_cancel(
        j->pending, j->timeout_sec, &j->srv->shutdown_requested, err, sizeof(err));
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
    if (j->srv->active_rpc_workers > 0) {
        j->srv->active_rpc_workers--;
    }
    if (j->srv->active_rpc_workers == 0) {
        pthread_cond_broadcast(&j->srv->rpc_workers_cond);
    }
    pthread_mutex_unlock(&j->srv->state_lock);
    app_srv_release(j->srv);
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
            if (!sp || !sp[0]) {
                continue;
            }
            int n = snprintf(scopes + pos, sizeof(scopes) - pos, "%s%s", pos ? " " : "", sp);
            if (n < 0 || pos + (size_t)n >= sizeof(scopes)) {
                pos = sizeof(scopes) - 1;
                break;
            }
            pos += (size_t)n;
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
    if (srv->shutdown_requested) {
        pthread_mutex_unlock(&srv->state_lock);
        coding_local_mcp_oauth_pending_free(pending);
        free(job);
        app_srv_send_error_with_id(srv, id_node, -32000, "server is shutting down");
        return;
    }
    srv->active_rpc_workers++;
    app_srv_retain(srv);
    pthread_t th;
    if (pthread_create(&th, NULL, oauth_login_worker, job) != 0) {
        app_srv_release(srv);
        if (srv->active_rpc_workers > 0) srv->active_rpc_workers--;
        if (srv->active_rpc_workers == 0) pthread_cond_broadcast(&srv->rpc_workers_cond);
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

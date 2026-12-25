#include "interfaces/http/controllers/ai_mcp_controller.h"
#include "interfaces/http/controllers/ai_mcp_controller_priv.h"
#include "application/mcp/usecases.h"
#include "application/mcp/commands.h"
#include "application/task/async_task_manager.h"
#include "domain/mcp/rules.h"
#include "services/ai/tools/mcp/mcp_bridge.h"
#include "application/auth/usecases.h"
#include "common/response.h"
#include "common/ctx.h"
#include "common/db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

/* Security gate: local executable scripts and stdio process-level MCP extensions are restricted to instance administrators (defends ordinary users from RCE) */
#include "ai_mcp_controller_internal.h"

int
ai_mcp_controller_priv_require_instance_admin(csilk_ctx_t* c, int64_t user_id)
{
    return require_instance_admin(c, user_id);
}

void
api_ai_mcp_servers_update(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     server_id = parse_query_int_strict(id_str, -1);
    if (server_id <= 0) {
        respond_bad_request(c, "Missing or invalid id");
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    const char* transport = body_get_str(body, "transport");
    if (transport && strcmp(transport, "stdio") == 0) {
        if (!require_instance_admin(c, user_id)) {
            csilk_json_free(body);
            return;
        }
    }

    const char* secret_ref = body_get_str(body, "secret_ref");
    if (!validate_secret_ref_access(c, user_id, secret_ref)) {
        csilk_json_free(body);
        return;
    }

    int timeout_ms = (int)db_get_num(body, "timeout_ms");
    if (timeout_ms <= 0) {
        timeout_ms = 30000;
    }

    mf_mcp_update_cmd_t cmd = {
        .user_id = user_id,
        .server_id = server_id,
        .name = body_get_str(body, "name"),
        .transport = body_get_str(body, "transport"),
        .url = body_get_str(body, "url"),
        .command = body_get_str(body, "command"),
        .args_json = body_get_str(body, "args"),
        .env_json = body_get_str(body, "env"),
        .headers_json = body_get_str(body, "headers"),
        .secret_ref = secret_ref,
        .timeout_ms = timeout_ms,
        .enabled = db_get_bool(body, "enabled") ? true : false,
    };

    mf_mcp_usecase_result_t res = {0};
    int                     rc = mf_mcp_usecase_update(db_get_pool(), &cmd, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        respond_ok_null(c);
    } else if (res.code == 1003) {
        respond_not_found(c);
    } else {
        respond_error(
            c, res.code ? res.code : 500, res.message[0] ? res.message : "Failed to update MCP server");
    }
}

/* Delete MCP server */
void
api_ai_mcp_servers_delete(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     server_id = parse_query_int_strict(id_str, -1);
    if (server_id <= 0) {
        respond_bad_request(c, "Missing or invalid id");
        return;
    }

    mf_mcp_delete_cmd_t cmd = {
        .user_id = user_id,
        .server_id = server_id,
    };

    mf_mcp_usecase_result_t res = {0};
    int                     rc = mf_mcp_usecase_delete(db_get_pool(), &cmd, &res);

    if (rc == 0 && res.code == 0) {
        respond_ok_null(c);
    } else if (res.code == 1003) {
        respond_not_found(c);
    } else {
        respond_error(
            c, res.code ? res.code : 500, res.message[0] ? res.message : "Failed to delete MCP server");
    }
}

/* List (including each server's cached tool count) */
void
api_ai_mcp_servers_list(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    int64_t page = 1;
    int64_t page_size = 20;
    parse_page_params(c, &page, &page_size);

    csilk_json_t* list = NULL;
    int64_t       total = 0;
    if (mf_mcp_usecase_list_paged(db_get_pool(), user_id, page, page_size, &list, &total) != 0) {
        respond_error(c, 500, "Failed to query MCP server list");
        return;
    }
    respond_page_ok(c, list ? list : csilk_json_array(), total, page, page_size);
}

/* Single server */
void
api_ai_mcp_servers_get(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     id = parse_query_int_strict(id_str, -1);
    if (id <= 0) {
        respond_bad_request(c, "Missing or invalid id");
        return;
    }

    csilk_json_t* obj = NULL;
    int           rc = mf_mcp_usecase_get(db_get_pool(), user_id, id, &obj);
    if (rc == 1) {
        respond_not_found(c);
        return;
    }
    if (rc != 0 || !obj) {
        respond_error(c, 500, "Failed to query MCP server");
        return;
    }
    respond_ok(c, obj);
}

/* Read a server's cached tools (without refetching) */
void
api_ai_mcp_servers_tools(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     id = parse_query_int_strict(id_str, -1);
    if (id <= 0) {
        respond_bad_request(c, "Missing or invalid id");
        return;
    }

    csilk_json_t* list = NULL;
    if (mf_mcp_usecase_tools(db_get_pool(), user_id, id, &list) != 0) {
        respond_error(c, 500, "Failed to query MCP tools");
        return;
    }
    respond_ok(c, list ? list : csilk_json_array());
}

typedef struct {
    int64_t server_id;
} mcp_refresh_task_arg_t;

static int
mcp_refresh_task_fn(csilk_db_pool_t*   pool,
                    int64_t task_id,
                    int64_t user_id,
                    void*   arg,
                    char**  out_result_json,
                    char*   err_buf,
                    size_t  err_cap)
{
    mcp_refresh_task_arg_t* targ = (mcp_refresh_task_arg_t*)arg;
    if (!targ || targ->server_id <= 0) {
        snprintf(err_buf, err_cap, "Invalid parameter");
        return -1;
    }

    mf_async_task_update_progress(pool, task_id, 20, "Connecting to and probing MCP server");

    size_t tool_count = 0;
    char*  err = NULL;
    int    rc = mcp_bridge_refresh_server(
        pool, user_id, targ->server_id, &tool_count, &err);

    csilk_json_t* data = csilk_json_object();
    csilk_json_add_int(data, "server_id", targ->server_id);
    if (rc != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "%s", err ? err : "MCP server connection or refresh failed");
        }
        csilk_json_add_bool(data, "success", false);
        csilk_json_add_string(data, "status", "failed");
        if (err) {
            csilk_json_add_string(data, "message", err);
            free(err);
        }
    } else {
        csilk_json_add_bool(data, "success", true);
        csilk_json_add_string(data, "status", "ok");
        csilk_json_add_int(data, "tool_count", (int)tool_count);
    }

    if (out_result_json) {
        *out_result_json = csilk_json_serialize(data, NULL);
    }
    csilk_json_free(data);
    return rc != 0 ? -1 : 0;
}

/* Probe / forced refetch: validate ownership then enqueue an async background task */
static void
mcp_server_refresh_enqueue(csilk_ctx_t* c, int64_t user_id, int64_t server_id)
{
    csilk_db_pool_t* pool = db_get_pool();
    csilk_json_t*    srv = NULL;
    if (mf_mcp_usecase_get(pool, user_id, server_id, &srv) != 0 || !srv) {
        if (srv) {
            csilk_json_free(srv);
        }
        respond_not_found(c);
        return;
    }
    csilk_json_free(srv);

    mcp_refresh_task_arg_t* arg = calloc(1, sizeof(*arg));
    if (!arg) {
        respond_error(c, 500, "Out of memory");
        return;
    }
    arg->server_id = server_id;

    char dedupe_key[64];
    snprintf(dedupe_key, sizeof(dedupe_key), "mcp:refresh:%lld", (long long)server_id);

    bool    deduplicated = false;
    int64_t task_id = mf_async_task_submit(pool,
                                           user_id,
                                           "mcp_server_refresh",
                                           dedupe_key,
                                           "Queued probe and MCP tool list refresh",
                                           mcp_refresh_task_fn,
                                           arg,
                                           free,
                                           &deduplicated);
    if (task_id <= 0) {
        respond_error(c, 500, "Failed to submit async MCP probe task");
        return;
    }

    mf_async_task_respond_submitted(c, task_id, "mcp_server_refresh", deduplicated, NULL);
}

void
api_ai_mcp_servers_test(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }
    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     id = parse_query_int_strict(id_str, -1);
    if (id <= 0) {
        respond_bad_request(c, "Missing or invalid id");
        return;
    }
    mcp_server_refresh_enqueue(c, user_id, id);
}

void
api_ai_mcp_servers_refresh(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }
    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     id = parse_query_int_strict(id_str, -1);
    if (id <= 0) {
        respond_bad_request(c, "Missing or invalid id");
        return;
    }
    mcp_server_refresh_enqueue(c, user_id, id);
}

void
register_ai_mcp_routes(csilk_app_t* app)
{
    csilk_app_get_ext(app,
                      "/api/ai/mcp/servers",
                      api_ai_mcp_servers_list,
                      nullptr,
                      "mcp_server_list_resp_t",
                      "List MCP servers",
                      "Returns all MCP servers for the current user with tool cache counts");

    csilk_app_post_ext(app,
                       "/api/ai/mcp/servers",
                       api_ai_mcp_servers_create,
                       "mcp_server_req_t",
                       "mcp_server_create_resp_t",
                       "Create MCP server",
                       "Create a new MCP server configuration");

    csilk_app_get_ext(app,
                      "/api/ai/mcp/servers/:id",
                      api_ai_mcp_servers_get,
                      nullptr,
                      "mcp_server_resp_t",
                      "Get MCP server",
                      "Get a single MCP server by ID");

    csilk_app_put_ext(app,
                      "/api/ai/mcp/servers/:id",
                      api_ai_mcp_servers_update,
                      "mcp_server_req_t",
                      "mcp_server_resp_t",
                      "Update MCP server",
                      "Update an existing MCP server");

    csilk_app_delete_ext(app,
                         "/api/ai/mcp/servers/:id",
                         api_ai_mcp_servers_delete,
                         nullptr,
                         nullptr,
                         "Delete MCP server",
                         "Delete an MCP server and its cached tools");

    csilk_app_get_ext(app,
                      "/api/ai/mcp/servers/:id/tools",
                      api_ai_mcp_servers_tools,
                      nullptr,
                      "mcp_tool_list_resp_t",
                      "List cached MCP tools",
                      "Returns cached tool definitions for the given server");

    csilk_app_post_ext(app,
                       "/api/ai/mcp/servers/:id/test",
                       api_ai_mcp_servers_test,
                       nullptr,
                       nullptr,
                       "Test MCP server connection",
                       "Probe the MCP server (initialize + tools/list); M2 implementation");

    csilk_app_post_ext(app,
                       "/api/ai/mcp/servers/:id/refresh",
                       api_ai_mcp_servers_refresh,
                       nullptr,
                       nullptr,
                       "Refresh MCP tools",
                       "Force re-fetch tools/list; M2 implementation");

    csilk_app_post_ext(app,
                       "/api/ai/mcp/scripts",
                       api_ai_mcp_scripts_upload,
                       nullptr,
                       "mcp_script_upload_resp_t",
                       "Upload MCP script",
                       "Upload a custom python/node/bash script for stdio MCP execution");

    csilk_app_get_ext(app,
                      "/api/ai/mcp/scripts",
                      api_ai_mcp_scripts_list,
                      nullptr,
                      "mcp_script_list_resp_t",
                      "List uploaded MCP scripts",
                      "List all custom scripts uploaded by current user");

    csilk_app_delete_ext(app,
                         "/api/ai/mcp/scripts/:filename",
                         api_ai_mcp_scripts_delete,
                         nullptr,
                         nullptr,
                         "Delete MCP script",
                         "Delete an uploaded custom MCP script");
}

#include "application/mcp/usecases.h"
#include "domain/auth/repository.h"
#include "domain/mcp/entity.h"
#include "domain/mcp/rules.h"
#include "domain/mcp/repository.h"
#include "infrastructure/repositories/mcp_server_repo_impl.h"
#include "services/ai/tools/mcp/mcp_stdio_pool.h"
#include "infrastructure/config/secret.h"
#include "common/db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Whether private/loopback addresses are allowed (PICO_AGENT_MCP_ALLOW_LOCAL=1) */
static bool
mcp_allow_local(void)
{
    const char* v = config_env_get("PICO_AGENT_MCP_ALLOW_LOCAL", NULL, 0, "0");
    return v && strcmp(v, "1") == 0;
}

/* Validate the combination of transport and related fields in create/update commands */
static int
validate_cmd_common(const char*              name,
                    const char*              transport,
                    const char*              url,
                    const char*              command,
                    int                      timeout_ms,
                    mf_mcp_usecase_result_t* res)
{
    if (!mf_mcp_rule_validate_name(name)) {
        res->code = 1002;
        snprintf(res->message, sizeof(res->message), "Invalid MCP name: must be 1-64 lowercase letters, digits, '_' or '-'");
        return -1;
    }
    if (!mf_mcp_rule_validate_transport(transport)) {
        res->code = 1002;
        snprintf(res->message, sizeof(res->message), "transport must be http or stdio");
        return -1;
    }
    if (strcmp(transport, "http") == 0) {
        if (!mf_mcp_rule_validate_url(url, mcp_allow_local())) {
            res->code = 1002;
            snprintf(res->message,
                     sizeof(res->message),
                     "Invalid url: must be http/https, and host must not be private/loopback (unless "
                     "PICO_AGENT_MCP_ALLOW_LOCAL=1)");
            return -1;
        }
    } else {
        if (!mf_mcp_rule_validate_command(command)) {
            res->code = 1002;
            snprintf(res->message,
                     sizeof(res->message),
                     "Invalid command: length <= 512 and shell metacharacters ; & | ` $ > < are forbidden");
            return -1;
        }
    }
    if (!mf_mcp_rule_validate_timeout_ms(timeout_ms)) {
        res->code = 1002;
        snprintf(res->message, sizeof(res->message), "timeout_ms must be in the range 1000-120000");
        return -1;
    }
    return 0;
}

/* Validate secret_ref permissions and whitelist: when non-empty, only the instance administrator may configure it (1004), and it must match MCP_SECRET_[A-Za-z0-9_]+ (1002) */
static int
validate_secret_ref_cmd(csilk_db_pool_t*                    pool,
                        int64_t                  user_id,
                        const char*              secret_ref,
                        mf_mcp_usecase_result_t* res)
{
    if (!secret_ref || !secret_ref[0]) {
        return 0;
    }
    if (!mf_auth_repo_is_instance_admin(pool, user_id)) {
        res->code = 1004;
        snprintf(res->message, sizeof(res->message), "Only the instance administrator may configure secret_ref");
        return -1;
    }
    if (!mf_mcp_secret_ref_valid(secret_ref)) {
        res->code = 1002;
        snprintf(
            res->message, sizeof(res->message), "Invalid secret_ref: only MCP_SECRET_[A-Za-z0-9_]+ is allowed");
        return -1;
    }
    return 0;
}

/* Convert mcp_server_t into a JSON object. tool_count is prefetched by the caller via a single GROUP BY query;
   this function no longer loads the full tool cache per server (the old implementation did N full loads for N servers). */
static csilk_json_t*
server_to_json(const mf_mcp_server_t* s, size_t tool_count)
{
    csilk_json_t* obj = csilk_json_object();
    csilk_json_add_number(obj, "id", (double)s->id);
    csilk_json_add_number(obj, "user_id", (double)s->user_id);
    csilk_json_add_string(obj, "name", s->name);
    csilk_json_add_string(
        obj, "transport", (s->transport == MCP_TRANSPORT_STDIO) ? "stdio" : "http");
    csilk_json_add_string(obj, "url", s->url[0] ? s->url : "");
    csilk_json_add_string(obj, "command", s->command[0] ? s->command : "");
    csilk_json_add_string(obj, "args", s->args_json);
    csilk_json_add_string(obj, "env", s->env_json);
    csilk_json_add_string(obj, "headers", s->headers_json);
    csilk_json_add_string(obj, "secret_ref", s->secret_ref);
    csilk_json_add_number(obj, "enabled", s->enabled ? 1.0 : 0.0);
    csilk_json_add_number(obj, "timeout_ms", (double)s->timeout_ms);
    csilk_json_add_string(obj, "discovered_at", s->discovered_at);
    csilk_json_add_string(obj, "created_at", s->created_at);
    csilk_json_add_string(obj, "updated_at", s->updated_at);
    csilk_json_add_number(obj, "tool_count", (double)tool_count);

    return obj;
}

/* Look up a server's tool count in the counts map; missing means 0. */
static size_t
count_for_server(const mf_mcp_tool_count_t* pairs, size_t pair_count, int64_t server_id)
{
    for (size_t i = 0; i < pair_count; i++) {
        if (pairs[i].server_id == server_id) {
            return pairs[i].count;
        }
    }
    return 0;
}

int
mf_mcp_usecase_list_paged(csilk_db_pool_t*          pool,
                          int64_t        user_id,
                          int64_t        page,
                          int64_t        page_size,
                          csilk_json_t** out_list,
                          int64_t*       out_total)
{
    mf_mcp_server_t* servers = NULL;
    size_t           count = 0;
    int64_t          total = 0;
    if (mf_mcp_server_repo_list_paged(pool, user_id, page, page_size, &servers, &count, &total) !=
        0) {
        return -1;
    }

    /* Fetch tool counts for all servers in one GROUP BY query, replacing the old per-server full load. */
    mf_mcp_tool_count_t* pairs = NULL;
    size_t               pair_count = 0;
    mf_mcp_server_tool_repo_counts_for_user(pool, user_id, &pairs, &pair_count);

    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < count; i++) {
        size_t tc = count_for_server(pairs, pair_count, servers[i].id);
        csilk_json_add_item(arr, server_to_json(&servers[i], tc));
    }
    mf_mcp_tool_counts_free(pairs, pair_count);
    mf_mcp_server_repo_free_list(servers, count);
    *out_list = arr;
    if (out_total) {
        *out_total = total;
    }
    return 0;
}

int
mf_mcp_usecase_list(csilk_db_pool_t* pool, int64_t user_id, csilk_json_t** out_list)
{
    return mf_mcp_usecase_list_paged(pool, user_id, 1, 500, out_list, NULL);
}

int
mf_mcp_usecase_get(csilk_db_pool_t* pool, int64_t user_id, int64_t server_id, csilk_json_t** out_obj)
{
    mf_mcp_server_t s = {0};
    int             rc = mf_mcp_server_repo_find_by_id(pool, user_id, server_id, &s);
    if (rc == 1) {
        *out_obj = NULL;
        return 1; /* does not exist */
    }
    if (rc != 0) {
        return -1;
    }
    /* Single get also uses the same GROUP BY map (all caches for this user) to get the server's count. */
    mf_mcp_tool_count_t* pairs = NULL;
    size_t               pair_count = 0;
    mf_mcp_server_tool_repo_counts_for_user(pool, user_id, &pairs, &pair_count);
    size_t tc = count_for_server(pairs, pair_count, s.id);
    *out_obj = server_to_json(&s, tc);
    mf_mcp_tool_counts_free(pairs, pair_count);
    return 0;
}

int
mf_mcp_usecase_create(csilk_db_pool_t*                      pool,
                      const mf_mcp_create_cmd_t* cmd,
                      int64_t*                   out_id,
                      mf_mcp_usecase_result_t*   out_res)
{
    mf_mcp_usecase_result_t local = {0};
    if (!out_res) {
        out_res = &local;
    }

    int rc = 0;
    if (cmd->transport && strcmp(cmd->transport, "stdio") == 0 &&
        !mf_auth_repo_is_instance_admin(pool, cmd->user_id)) {
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "Only the instance administrator may configure stdio MCP servers");
        return -1;
    }
    rc = validate_secret_ref_cmd(pool, cmd->user_id, cmd->secret_ref, out_res);
    if (rc != 0) {
        return rc;
    }

    rc = validate_cmd_common(
        cmd->name, cmd->transport, cmd->url, cmd->command, cmd->timeout_ms, out_res);
    if (rc != 0) {
        return rc;
    }

    mf_mcp_server_t s = {0};
    strncpy(s.name, cmd->name, sizeof(s.name) - 1);
    s.name[sizeof(s.name) - 1] = '\0';
    s.transport = (strcmp(cmd->transport, "stdio") == 0) ? MCP_TRANSPORT_STDIO : MCP_TRANSPORT_HTTP;
    if (cmd->url) {
        strncpy(s.url, cmd->url, sizeof(s.url) - 1);
    }
    if (cmd->command) {
        strncpy(s.command, cmd->command, sizeof(s.command) - 1);
    }
    if (cmd->args_json) {
        strncpy(s.args_json, cmd->args_json, sizeof(s.args_json) - 1);
    }
    if (cmd->env_json) {
        strncpy(s.env_json, cmd->env_json, sizeof(s.env_json) - 1);
    }
    if (cmd->headers_json) {
        strncpy(s.headers_json, cmd->headers_json, sizeof(s.headers_json) - 1);
    }
    if (cmd->secret_ref) {
        strncpy(s.secret_ref, cmd->secret_ref, sizeof(s.secret_ref) - 1);
    }
    s.enabled = cmd->has_enabled ? cmd->enabled : true;
    s.timeout_ms = cmd->timeout_ms > 0 ? cmd->timeout_ms : 30000;

    if (mf_mcp_server_repo_create(pool, cmd->user_id, &s, out_id) != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to create MCP server");
        return -1;
    }
    out_res->code = 0;
    return 0;
}

int
mf_mcp_usecase_update(csilk_db_pool_t* pool, const mf_mcp_update_cmd_t* cmd, mf_mcp_usecase_result_t* out_res)
{
    mf_mcp_usecase_result_t local = {0};
    if (!out_res) {
        out_res = &local;
    }

    int rc = 0;
    if (cmd->transport && strcmp(cmd->transport, "stdio") == 0 &&
        !mf_auth_repo_is_instance_admin(pool, cmd->user_id)) {
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "Only the instance administrator may configure stdio MCP servers");
        return -1;
    }
    rc = validate_secret_ref_cmd(pool, cmd->user_id, cmd->secret_ref, out_res);
    if (rc != 0) {
        return rc;
    }

    rc = validate_cmd_common(
        cmd->name, cmd->transport, cmd->url, cmd->command, cmd->timeout_ms, out_res);
    if (rc != 0) {
        return rc;
    }

    mf_mcp_server_t s = {0};
    strncpy(s.name, cmd->name, sizeof(s.name) - 1);
    s.name[sizeof(s.name) - 1] = '\0';
    s.transport = (strcmp(cmd->transport, "stdio") == 0) ? MCP_TRANSPORT_STDIO : MCP_TRANSPORT_HTTP;
    if (cmd->url) {
        strncpy(s.url, cmd->url, sizeof(s.url) - 1);
    }
    if (cmd->command) {
        strncpy(s.command, cmd->command, sizeof(s.command) - 1);
    }
    if (cmd->args_json) {
        strncpy(s.args_json, cmd->args_json, sizeof(s.args_json) - 1);
    }
    if (cmd->env_json) {
        strncpy(s.env_json, cmd->env_json, sizeof(s.env_json) - 1);
    }
    if (cmd->headers_json) {
        strncpy(s.headers_json, cmd->headers_json, sizeof(s.headers_json) - 1);
    }
    if (cmd->secret_ref) {
        strncpy(s.secret_ref, cmd->secret_ref, sizeof(s.secret_ref) - 1);
    }
    s.enabled = cmd->enabled;
    s.timeout_ms = cmd->timeout_ms > 0 ? cmd->timeout_ms : 30000;

    int up_rc = mf_mcp_server_repo_update(pool, cmd->user_id, cmd->server_id, &s);
    if (up_rc == 0) {
        mf_mcp_stdio_pool_evict_server(cmd->user_id, cmd->server_id);
    }
    if (up_rc == 1) {
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "MCP server not found");
    } else if (up_rc != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to update MCP server");
    }
    return up_rc == 0 ? 0 : up_rc;
}

int
mf_mcp_usecase_delete(csilk_db_pool_t* pool, const mf_mcp_delete_cmd_t* cmd, mf_mcp_usecase_result_t* out_res)
{
    mf_mcp_usecase_result_t local = {0};
    if (!out_res) {
        out_res = &local;
    }

    int rc = mf_mcp_server_repo_delete(pool, cmd->user_id, cmd->server_id);
    if (rc == 0) {
        mf_mcp_stdio_pool_evict_server(cmd->user_id, cmd->server_id);
    }
    if (rc == 1) {
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "MCP server not found");
    } else if (rc != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to delete MCP server");
    }
    return rc == 0 ? 0 : rc;
}

int
mf_mcp_usecase_tools(csilk_db_pool_t* pool, int64_t user_id, int64_t server_id, csilk_json_t** out_list)
{
    mf_mcp_server_t s = {0};
    int             rc = mf_mcp_server_repo_find_by_id(pool, user_id, server_id, &s);
    if (rc != 0) {
        *out_list = NULL;
        return rc; /* 1=not found, -1=database error */
    }

    mf_mcp_server_tool_t* tools = NULL;
    size_t                count = 0;
    if (mf_mcp_server_tool_repo_load(pool, user_id, server_id, &tools, &count) != 0) {
        *out_list = csilk_json_array();
        return 0;
    }

    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < count; i++) {
        const mf_mcp_server_tool_t* t = &tools[i];
        csilk_json_t*               obj = csilk_json_object();
        csilk_json_add_number(obj, "id", (double)t->id);
        csilk_json_add_number(obj, "server_id", (double)t->server_id);
        csilk_json_add_string(obj, "tool_name", t->tool_name);
        csilk_json_add_string(obj, "qualified_name", t->qualified_name);
        csilk_json_add_string(obj, "description", t->description);
        csilk_json_add_string(obj, "input_schema", t->input_schema);
        csilk_json_add_number(obj, "is_mutation", t->is_mutation ? 1.0 : 0.0);
        csilk_json_add_string(obj, "risk_level", t->risk_level);
        csilk_json_add_string(obj, "fetched_at", t->fetched_at);
        csilk_json_add_item(arr, obj);
    }
    mf_mcp_server_tool_repo_free_list(tools, count);
    *out_list = arr;
    return 0;
}

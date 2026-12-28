#include "services/ai/tools/mcp/mcp_bridge.h"
#include "services/ai/tools/mcp/mcp_bridge_priv.h"
#include "services/ai/tools/mcp/mcp_client.h"
#include "services/ai/policy/audit.h"
#include "domain/auth/repository.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int
mcp_bridge_priv_copy_builtin_tools(csilk_ai_tool_t*       merged,
                                   const csilk_ai_tool_t* builtin,
                                   size_t                 builtin_count,
                                   size_t*                off)
{
    for (size_t i = 0; i < builtin_count; i++) {
        char* bname =
            (char*)calloc(1, strlen(builtin[i].function.name ? builtin[i].function.name : "") + 1);
        char* bdesc = (char*)calloc(
            1, strlen(builtin[i].function.description ? builtin[i].function.description : "") + 1);
        if (!bname || !bdesc) {
            free(bname);
            free(bdesc);
            return -1;
        }
        snprintf(bname, strlen(builtin[i].function.name ? builtin[i].function.name : "") + 1, "%s",
                 builtin[i].function.name ? builtin[i].function.name : "");
        snprintf(bdesc, strlen(builtin[i].function.description ? builtin[i].function.description : "") + 1, "%s",
                 builtin[i].function.description ? builtin[i].function.description : "");
        /* csilk_json_copy returns NULL for immutable JSON (u.ival non-NULL, u.raw NULL)
            due to the !v->u.raw check, causing the LLM to receive no schema.
            Use serialize->parse deep copy instead to guarantee parameters_json is always available. */
        csilk_json_t* bparams = NULL;
        if (builtin[i].function.parameters_json) {
            size_t blen = 0;
            char*  bstr =
                csilk_json_serialize((csilk_json_t*)builtin[i].function.parameters_json, &blen);
            if (bstr) {
                bparams = csilk_json_parse(bstr);
                free(bstr);
            }
            if (!bparams) {
                bparams = csilk_json_object(); /* Fall back to an empty schema on serialization/parse failure */
            }
        }
        merged[*off] = (csilk_ai_tool_t){
            .type = "function",
            .function =
                {
                           .name = bname,
                           .description = bdesc,
                           .parameters_json = bparams,
                           },
        };
        (*off)++;
    }
    return 0;
}

void
mcp_bridge_free_merged(const csilk_ai_tool_t* arr, size_t count)
{
    if (!arr || count == 0) {
        return;
    }
    /* Each name/description in the array is a heap string and parameters_json a heap schema; deep-free all uniformly */
    for (size_t i = 0; i < count; i++) {
        free((void*)arr[i].function.name);
        free((void*)arr[i].function.description);
        if (arr[i].function.parameters_json) {
            csilk_json_free((csilk_json_t*)arr[i].function.parameters_json);
        }
    }
    free((void*)arr);
}

char*
mcp_bridge_priv_serialize_args(const csilk_json_t* args)
{
    /* Serialize tool arguments (use a local empty object when args is NULL; serialize does not take ownership so free manually) */
    char* args_str = NULL;
    if (args) {
        size_t args_len = 0;
        args_str = csilk_json_serialize(args, &args_len);
    }
    if (!args_str) {
        csilk_json_t* empty = csilk_json_object();
        if (empty) {
            size_t empty_len = 0;
            args_str = csilk_json_serialize(empty, &empty_len);
            csilk_json_free(empty);
        }
        if (!args_str) {
            args_str = strdup("{}");
        }
    }
    return args_str;
}

void
mcp_bridge_priv_record_audit(const ai_tool_context_t* ctx,
                             const char*              tool_name,
                             ai_risk_level_t          risk,
                             bool                     is_err,
                             int                      call_failed)
{
    ai_audit_record_t audit = {
        .stage = AI_AUDIT_STAGE_EXECUTION,
        .actor_id = ctx->user_id,
        .session_id = ctx->session_id,
        .risk = risk,
        .timestamp = (int64_t)time(NULL),
        .success = !is_err && !call_failed,
    };
    snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name);
    snprintf(audit.result_summary,
             sizeof(audit.result_summary),
             (is_err || call_failed) ? "MCP tool call failed" : "MCP tool call succeeded");
    ai_audit_log(&audit);
}

/* ================================================================== */
/* controller /test + /refresh implementation                                   */
/* ================================================================== */

int
mcp_bridge_refresh_server(
    csilk_db_pool_t* pool, int64_t user_id, int64_t server_id, size_t* out_count, char** out_err)
{
    if (out_count) {
        *out_count = 0;
    }
    if (out_err) {
        *out_err = NULL;
    }
    if (!pool || user_id <= 0 || server_id <= 0) {
        if (out_err) {
            *out_err = strdup("invalid arguments");
        }
        return -1;
    }

    /* Get server config (validate ownership) */
    mf_mcp_server_t server;
    memset(&server, 0, sizeof(server));
    int find_rc = mf_mcp_server_repo_find_by_id(pool, user_id, server_id, &server);
    if (find_rc == 1) {
        if (out_err) {
            *out_err = strdup("no such MCP server");
        }
        return -1;
    }
    if (find_rc < 0) {
        if (out_err) {
            *out_err = strdup("mcp_server_lookup_failed");
        }
        return -1;
    }
    if (server.transport == MCP_TRANSPORT_STDIO &&
        !mf_auth_repo_is_instance_admin(pool, user_id)) {
        if (out_err) {
            *out_err = strdup("stdio MCP server requires admin privilege");
        }
        return -1;
    }

    /* Establish client -> initialize -> tools/list */
    mf_mcp_client_t* c = mf_mcp_client_new(&server);
    if (!c) {
        if (out_err) {
            *out_err = strdup("mcp_client_alloc_failed");
        }
        return -1;
    }

    char err[256] = {0};
    if (mf_mcp_client_initialize(c, err, sizeof(err)) != 0) {
        const char* msg = err[0] ? err : "mcp initialize failed";
        mf_mcp_client_free(c);
        if (out_err) {
            *out_err = strdup(msg);
        }
        return -1;
    }

    mf_mcp_server_tool_t* tools = NULL;
    size_t                count = 0;
    int                   list_rc = mf_mcp_client_list_tools(c, server_id, user_id, &tools, &count);
    mf_mcp_client_free(c);

    if (list_rc != 0) {
        if (tools) {
            free(tools);
        }
        if (out_err) {
            *out_err = strdup("tools/list failed");
        }
        return -1;
    }

    /* Write back cache + discovered_at */
    int upsert_rc = mf_mcp_server_tool_repo_upsert(pool, user_id, server_id, tools, count);
    if (tools) {
        free(tools);
    }
    if (upsert_rc != 0) {
        if (out_err) {
            *out_err = strdup("failed to upsert tool cache");
        }
        return -1;
    }

    /* Update server discovered_at (non-fatal failure, tool cache already succeeded) */
    if (mf_mcp_server_repo_touch_discovered(pool, user_id, server_id) != 0) {
        /* Non-fatal */
    }

    if (out_count) {
        *out_count = count;
    }
    return 0;
}

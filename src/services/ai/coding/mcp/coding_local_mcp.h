#pragma once

#include "csilk/csilk.h"
#include "csilk/drivers/ai.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char name[128];
    char transport[16]; /* "stdio" or "http" */
    char target[512];   /* command or url */
    bool enabled;
    bool lazy_startup;
    int  timeout_ms;
} coding_local_mcp_server_info_t;

typedef struct {
    char   name[128];
    char   transport[16];
    bool   enabled;
    bool   lazy_startup;
    char   startup_state[24]; /* "idle" | "starting" | "ready" | "error" | "disabled" */
    char   auth_status[24];   /* "unsupported" | "not_logged_in" | "bearer_token" | "oauth" | "oauth_required" */
    size_t tool_count;
    size_t resource_count;
    char   last_error[256];
    long   last_duration_ms;
} coding_local_mcp_status_t;

typedef int (*coding_mcp_elicitation_cb_t)(const char* server_name,
                                           const char* params_json,
                                           char*       out_response_json,
                                           size_t      out_cap,
                                           void*       user_data);

typedef struct coding_mcp_oauth_pending_s coding_mcp_oauth_pending_t;

/**
 * @brief List configured local MCP servers from user/workspace mcp.json & config.json.
 */
size_t coding_local_mcp_list_servers(const char*                     workspace_root,
                                     coding_local_mcp_server_info_t* out,
                                     size_t                          max_items);

/**
 * @brief Add or update a local MCP server in <pico_home>/mcp.json.
 */
int coding_local_mcp_add_server(const char*        name,
                                const char*        command_or_url,
                                const char* const* args,
                                size_t             arg_count,
                                bool               is_http,
                                char*              err_buf,
                                size_t             err_cap);

int coding_local_mcp_add_server_ex(const char*        name,
                                   const char*        command_or_url,
                                   const char* const* args,
                                   size_t             arg_count,
                                   bool               is_http,
                                   const char* const* env_kvs,
                                   size_t             env_count,
                                   const char* const* header_kvs,
                                   size_t             header_count,
                                   int                timeout_ms,
                                   char*              err_buf,
                                   size_t             err_cap);

int coding_local_mcp_set_enabled(const char* name,
                                 bool        enabled,
                                 char*       err_buf,
                                 size_t      err_cap);

char* coding_local_mcp_get_server_json(const char* workspace_root, const char* name);

/**
 * @brief Remove a local MCP server from <pico_home>/mcp.json.
 */
int coding_local_mcp_remove_server(const char* name, char* err_buf, size_t err_cap);

/**
 * @brief Connect to a named local MCP server, run initialize + tools/list.
 */
int coding_local_mcp_test_server(const char* workspace_root,
                                 const char* name,
                                 size_t*     out_tool_count,
                                 char*       err_buf,
                                 size_t      err_cap);

/**
 * @brief Build csilk_ai_tool_t definitions for all enabled local MCP servers.
 *        Qualified tool names have the form `mcp_local__<server>__<tool>` (<=64 chars, LLM-safe).
 */
csilk_ai_tool_t* coding_local_mcp_build_tools(const char* workspace_root, size_t* out_count);

/**
 * @brief Free array returned by coding_local_mcp_build_tools().
 */
void coding_local_mcp_free_tools(csilk_ai_tool_t* tools, size_t count);

/**
 * @brief Invalidate cached local MCP tool discovery results and shut down pooled stdio clients.
 */
void coding_local_mcp_invalidate_cache(void);

/**
 * @brief Enable or disable persistent stdio MCP session pooling.
 */
void coding_local_mcp_set_pool_enabled(bool enabled);

/**
 * @brief Returns true if persistent stdio MCP session pooling is enabled.
 */
bool coding_local_mcp_is_pool_enabled(void);

/**
 * @brief Enable or disable lazy MCP server startup globally.
 */
void coding_local_mcp_set_lazy_startup(bool enabled);
bool coding_local_mcp_is_lazy_startup(void);

/**
 * @brief Register the process-level MCP elicitation callback (UI / app-server).
 */
void coding_local_mcp_set_elicitation_handler(coding_mcp_elicitation_cb_t cb, void* user_data);

/**
 * @brief Snapshot startup and auth status for all configured local MCP servers.
 */
size_t coding_local_mcp_get_status_list(const char*                workspace_root,
                                        coding_local_mcp_status_t* out,
                                        size_t                     max_items);

/**
 * @brief Call a specific server's tool directly (triggers lazy connect if needed).
 */
char* coding_local_mcp_call_server_tool(const char*          workspace_root,
                                        const char*          server_name,
                                        const char*          tool_name,
                                        const csilk_json_t*  args,
                                        const volatile bool* cancel_token,
                                        bool*                out_is_error,
                                        char*                err_buf,
                                        size_t               err_cap);

/* ---- OAuth helpers (coding_local_mcp_oauth.c) ---- */
int  coding_local_mcp_oauth_get_bearer(const char* server_name, char* out_tok, size_t tok_cap);
bool coding_local_mcp_oauth_has_token(const char* server_name);
int  coding_local_mcp_oauth_logout(const char* server_name, char* err_buf, size_t err_cap);
int  coding_local_mcp_oauth_start_login(const char*                  workspace_root,
                                        const char*                  server_name,
                                        const char*                  scopes_override,
                                        const char*                  client_registration,
                                        char*                        out_auth_url,
                                        size_t                       url_cap,
                                        char*                        out_login_id,
                                        size_t                       login_cap,
                                        coding_mcp_oauth_pending_t** out_pending,
                                        char*                        err_buf,
                                        size_t                       err_cap);
int  coding_local_mcp_oauth_await_login_cancel(coding_mcp_oauth_pending_t* pending,
                                               int                         timeout_sec,
                                               const volatile bool*        cancel_token,
                                               char*                       err_buf,
                                               size_t                      err_cap);
int  coding_local_mcp_oauth_await_login(coding_mcp_oauth_pending_t* pending,
                                        int                         timeout_sec,
                                        char*                       err_buf,
                                        size_t                      err_cap);
void coding_local_mcp_oauth_pending_free(coding_mcp_oauth_pending_t* pending);

/**
 * @brief List discovered tool names (unqualified) for a given local MCP server.
 */
size_t coding_local_mcp_list_server_tools(const char* workspace_root,
                                          const char* server_name,
                                          char        out_names[][128],
                                          size_t      max_items);

/**
 * @brief Route a `mcp_local__<server>__<tool>` (or legacy `mcp_local:<server>:<tool>`) call
 *        to the corresponding local MCP server.
 */
char* coding_local_mcp_dispatch_cancel(const char*          workspace_root,
                                        const char*          qualified_name,
                                        const csilk_json_t*  args,
                                        const volatile bool* cancel_token);

char* coding_local_mcp_dispatch(const char*         workspace_root,
                                const char*         qualified_name,
                                const csilk_json_t* args);

/**
 * @brief List MCP resources across all enabled local MCP servers (or one filtered server).
 */
char* coding_local_mcp_list_resources(const char* workspace_root,
                                      const char* server_filter,
                                      char*       err_buf,
                                      size_t      err_cap);

/**
 * @brief List MCP resource templates across all enabled local MCP servers (or one filtered server).
 */
char* coding_local_mcp_list_resource_templates(const char* workspace_root,
                                               const char* server_filter,
                                               char*       err_buf,
                                               size_t      err_cap);

/**
 * @brief Read a single MCP resource URI from a named local MCP server.
 */
char* coding_local_mcp_read_resource(const char* workspace_root,
                                     const char* server_name,
                                     const char* uri,
                                     char*       err_buf,
                                     size_t      err_cap);

#ifdef __cplusplus
}
#endif

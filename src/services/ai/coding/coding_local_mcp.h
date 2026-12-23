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
    int  timeout_ms;
} coding_local_mcp_server_info_t;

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

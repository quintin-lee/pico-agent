#ifndef PICO_AGENT_CODING_LOCAL_MCP_PRIV_H
#define PICO_AGENT_CODING_LOCAL_MCP_PRIV_H

#include "services/ai/coding/coding_local_mcp.h"
#include "services/ai/tools/mcp/mcp_client.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LOCAL_MCP_MAX_SERVERS 32
#define LOCAL_MCP_MAX_TOOL_FILTERS 32
#define LOCAL_MCP_LLM_TOOL_NAME_MAX 64

typedef struct {
    char   enabled_tools[LOCAL_MCP_MAX_TOOL_FILTERS][128];
    size_t enabled_count;
    char   disabled_tools[LOCAL_MCP_MAX_TOOL_FILTERS][128];
    size_t disabled_count;
} coding_lmcp_tool_filter_t;

typedef struct {
    mf_mcp_server_t           servers[LOCAL_MCP_MAX_SERVERS];
    coding_lmcp_tool_filter_t filters[LOCAL_MCP_MAX_SERVERS];
    size_t                    count;
    char                      fingerprint[512];
} coding_lmcp_cfg_t;

/* Exported by coding_local_mcp_config.c */
bool                   coding_lmcp_get_pico_home(char* out, size_t cap);
int                    coding_lmcp_ensure_dir(const char* path);
csilk_json_t*          coding_lmcp_read_json_file(const char* path);
int                    coding_lmcp_write_json_atomic(const char* path, const csilk_json_t* doc);
bool                   coding_lmcp_tool_is_allowed(const coding_lmcp_tool_filter_t* flt,
                                                   const char*                      tool_name);
void                   coding_lmcp_load_all_servers(const char*        workspace_root,
                                                    coding_lmcp_cfg_t* cfg);
const mf_mcp_server_t* coding_lmcp_find_server_by_name(const coding_lmcp_cfg_t* cfg,
                                                       const char*              name);

/* Exported by coding_local_mcp_pool.c */
int64_t          coding_lmcp_pool_server_id(const mf_mcp_server_t* srv);
void             coding_lmcp_sanitize_segment(const char* src,
                                              char*       dst,
                                              size_t      dst_cap,
                                              const char* fallback);
mf_mcp_client_t* coding_lmcp_http_pool_acquire(const mf_mcp_server_t* srv,
                                               char*                  out_err,
                                               size_t                 err_cap);
void             coding_lmcp_http_pool_release(mf_mcp_client_t* client, bool discard);
bool             coding_lmcp_cache_resolve_name(const char* workspace_root,
                                                const char* fingerprint_or_null,
                                                const char* qualified_name,
                                                char*       out_server,
                                                size_t      server_cap,
                                                char*       out_tool,
                                                size_t      tool_cap,
                                                bool*       out_cache_fresh);

#endif /* PICO_AGENT_CODING_LOCAL_MCP_PRIV_H */

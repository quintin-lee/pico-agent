#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "csilk/csilk.h"
#include "csilk/drivers/ai.h"
#include "domain/mcp/entity.h"
#include "domain/mcp/repository.h"
#include "services/ai/tools/context.h"

/**
 * @file mcp_bridge.h
 * @brief MCP remote tool bridge layer - M2
 *
 * Bridges remote tools on MCP servers configured and probed by the user into
 * csilk_ai_tool_t definitions consumable by the LLM, and routes calls at runtime by the
 * "mcp__<serverId>__<tool>" prefix (compatible with legacy "mcp:<serverId>:<tool>")
 * to the remote MCP server for execution.
 *
 * Three key entry points:
 *  - mcp_bridge_merge_tools(): merges built-in tools + cached tools of the user's enabled MCP servers
 *    into one heap-allocated csilk_ai_tool_t* array (fed to LLM at loop.c step4, freed at step10)
 *  - mcp_bridge_dispatch(): dispatcher.c's routing target for "mcp__" / "mcp:" prefixed tool names,
 *    full 8-step chain (auth -> resolution -> schema -> R-MCP policy -> execution -> audit -> trace)
 *  - mcp_bridge_refresh_server(): controller /test + /refresh implementation,
 *    initialize + tools/list writing back mcp_server_tool cache + discovered_at
 */

/**
 * @brief Merge the current user's built-in + MCP tool definitions.
 *
 * @param pool     DB pool (for reading MCP tool cache)
 * @param user_id   user ID
 * @param out_count [out] total merged tool count
 * @return heap-allocated csilk_ai_tool_t* array (caller frees), or NULL
 *
 * Built-in tool names are static strings; MCP tool names are "mcp__<id>__<tool>" heap strings (<=64 chars),
 * description/parameters_json are also heap-allocated with each entry; caller must free each entry's pointers
 * before freeing the array itself (see mcp_bridge_free_merged).
 */
const csilk_ai_tool_t*
mcp_bridge_merge_tools(csilk_db_pool_t* pool, int64_t user_id, size_t* out_count);

/**
 * @brief Free the array returned by mcp_bridge_merge_tools and its internal heap pointers.
 *
 * Only safe for arrays returned by merge_tools (the built-in tool array is static and must not be passed).
 */
void mcp_bridge_free_merged(const csilk_ai_tool_t* arr, size_t count);

/**
 * @brief Route a "mcp__<serverId>__<tool>" (compatible with legacy "mcp:<serverId>:<tool>") call to a remote MCP server.
 *
 * Called by dispatcher.c upon detecting the "mcp__" / "mcp:" prefix in ai_tool_dispatch_parsed.
 * Returns a heap-allocated JSON result string (caller frees), or NULL.
 *
 * @param ctx      tool context (pool/user_id/session_id/trace_id/permissions)
 * @param tool_name e.g. "mcp__7__query_orders"
 * @param args     tool arguments JSON object
 */
char*
mcp_bridge_dispatch(const ai_tool_context_t* ctx, const char* tool_name, const csilk_json_t* args);

/**
 * @brief Probe and refresh an MCP server: initialize + tools/list, write back cache and discovered_at.
 *
 * @param pool      DB pool
 * @param user_id    user ID (for permission check)
 * @param server_id  target server
 * @param out_count [out] number of tools cached for this server after refresh
 * @param out_err   [out] failure reason (caller frees)
 * @return 0 success, -1 failure
 */
int mcp_bridge_refresh_server(
    csilk_db_pool_t* pool, int64_t user_id, int64_t server_id, size_t* out_count, char** out_err);

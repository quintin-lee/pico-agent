#pragma once

#include "csilk/csilk.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file mcp_server_controller.h
 * @brief Path B - expose pico-agent as an MCP server (streamable-HTTP JSON-RPC 2.0)
 *
 * Implements MCP protocol initialize / tools/list / tools/call on POST /mcp,
 * reusing the built-in ai_tool_t registry as the executor for tools/call.
 * Unlike existing REST controllers, this endpoint returns raw JSON-RPC messages (no {code,message,data} envelope).
 */

void register_mcp_server_routes(csilk_app_t* app);

#ifdef __cplusplus
}
#endif

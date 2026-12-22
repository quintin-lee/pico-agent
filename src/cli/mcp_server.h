#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Run pico-agent as a Codex-compatible stdio MCP server.
 *        Exposes `codex` and `codex-reply` tools over JSON-RPC 2.0 on stdin/stdout.
 */
int pico_mcp_server_run(int argc, char** argv);

#ifdef __cplusplus
}
#endif

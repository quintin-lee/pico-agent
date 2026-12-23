#pragma once

#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file mcp_config.h
 * @brief MCP runtime environment knobs (PICO_AGENT_MCP_* series), uniformly read via config/secret.h
 *
 * Design docs/design/MCP_SUPPORT_DESIGN.md section 9. Each function returns an integer with a default;
 * when unconfigured or invalid (<0), returns 0 meaning 'disable this limit'.
 */

/** MCP tool cache TTL (seconds). 0 means TTL expiration is disabled. */
int mf_mcp_config_cache_ttl_sec(void);

/** stdio child process pool limit. 0 means pool disabled (spawn per call). */
int mf_mcp_config_stdio_max_procs(void);

/** per-user per-minute MCP call rate limit. 0 means MCP-specific rate limit disabled. */
int mf_mcp_config_rate_per_min(void);

/** whether to allow private/loopback MCP server addresses (PICO_AGENT_MCP_ALLOW_LOCAL=1). */
bool mf_mcp_config_allow_local(void);

#ifdef __cplusplus
}
#endif

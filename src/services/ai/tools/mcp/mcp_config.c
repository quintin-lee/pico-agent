#include "services/ai/tools/mcp/mcp_config.h"
#include "infrastructure/config/secret.h"
#include <stdlib.h>
#include <string.h>

/* Read PICO_AGENT_MCP_CACHE_TTL, default 1800 seconds (30 minutes). Negative -> 0 (disable TTL). */
int
mf_mcp_config_cache_ttl_sec(void)
{
    char        buf[32];
    const char* v = config_env_get("PICO_AGENT_MCP_CACHE_TTL", buf, sizeof(buf), "1800");
    long        n = strtol(v, NULL, 10);
    return n < 0 ? 0 : (int)n;
}

/* Read PICO_AGENT_MCP_STDIO_MAX_PROCS, default 16. Negative -> 0 (disable pool). */
int
mf_mcp_config_stdio_max_procs(void)
{
    char        buf[32];
    const char* v = config_env_get("PICO_AGENT_MCP_STDIO_MAX_PROCS", buf, sizeof(buf), "16");
    long        n = strtol(v, NULL, 10);
    return n < 0 ? 0 : (int)n;
}

/* Read PICO_AGENT_MCP_RATE_PER_MIN, default 30. Negative -> 0 (disable MCP-specific rate limit). */
int
mf_mcp_config_rate_per_min(void)
{
    char        buf[32];
    const char* v = config_env_get("PICO_AGENT_MCP_RATE_PER_MIN", buf, sizeof(buf), "30");
    long        n = strtol(v, NULL, 10);
    return n < 0 ? 0 : (int)n;
}

/* PICO_AGENT_MCP_ALLOW_LOCAL=1 permits private/loopback addresses. Equivalent to the existing mcp_allow_local in usecases.c, centralized here for global reuse. */
bool
mf_mcp_config_allow_local(void)
{
    const char* v = config_env_get("PICO_AGENT_MCP_ALLOW_LOCAL", NULL, 0, "0");
    return v != NULL && strcmp(v, "1") == 0;
}

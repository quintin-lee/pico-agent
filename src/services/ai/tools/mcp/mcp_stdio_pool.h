#pragma once

#include <stddef.h>

#include "domain/mcp/entity.h"
#include "services/ai/tools/mcp/mcp_client.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file mcp_stdio_pool.h
 * @brief stdio MCP client session pool - reuses initialized child processes across dispatches
 *
 * Design docs/design/MCP_SUPPORT_DESIGN.md section 10: spawning stdio children is expensive
 * (fork+execve + MCP handshake). Pooling reuses the same client for (user, server) within the TTL
 * window instead of respawning per dispatch. Pool limit PICO_AGENT_MCP_STDIO_MAX_PROCS; entries idle
 * longer than PICO_AGENT_MCP_CACHE_TTL are reclaimed with SIGTERM->SIGKILL on next acquire/refresh.
 *
 * Thread safety: protected by an internal pthread_mutex, safe for concurrent acquire from multiple
 * threads (csilk event loop workers).
 */

/**
 * Get the initialized stdio client for (user, server); if absent, create+initialize and add to pool.
 * Returns NULL with non-NULL *err on failure (OOM/spawn/handshake failure).
 * Caller MUST call mf_mcp_stdio_pool_release when done (does not close child, only marks idle).
 * Automatically LRU-evicts the least-recently-used entry when the pool is full.
 */
mf_mcp_client_t* mf_mcp_stdio_pool_acquire(
    int64_t user_id, int64_t server_id, const mf_mcp_server_t* server, char* err, size_t err_sz);

/** Return a pool placeholder (does not close the child). If client is not a pool entry, call mf_mcp_client_free directly. */
void mf_mcp_stdio_pool_release(mf_mcp_client_t* client);

/** Discard and destroy a damaged or timed-out pool entry (no longer reused), also closing the child process. */
void mf_mcp_stdio_pool_discard(mf_mcp_client_t* client);

/** Evict the pool entry for (user_id, server_id) (destroy immediately if idle; mark stale and destroy on release if in-use/handshaking). */
int mf_mcp_stdio_pool_evict_server(int64_t user_id, int64_t server_id);

/** Proactively reclaim pool entries idle longer than TTL (SIGTERM->SIGKILL). Returns the number reclaimed. */
int mf_mcp_stdio_pool_evict_idle(void);

/** Forcefully destroy the entire pool (for process exit / test cleanup). Returns the number of entries destroyed. */
int mf_mcp_stdio_pool_shutdown(void);

#ifdef __cplusplus
}
#endif

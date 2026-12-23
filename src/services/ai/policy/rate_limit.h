#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file rate_limit.h
 * @brief User-level 'calls per minute' frequency limiter LRU component - eliminates the duplicate
 *        implementations copied into policy.c (global AI policy) and mcp_bridge.c (MCP-specific limiter).
 *
 * The component is pure mechanism: sliding minute window + per-user count + ring LRU eviction,
 * carrying no policy semantics. Both consumers hold independent instances (independent state and locks);
 * do not merge them, responsibility boundary is as follows:
 *
 *  - ai_policy global frequency limit (policy.c): covers all AI tool calls,
 *    limit from ai_policy_rules_t.max_frequency_per_minute (default 60/min).
 *    Outer loop evaluation counts (count=true); dispatcher / mcp_bridge second-gate
 *    evaluations are read-only (count=false), not double-counted.
 *  - MCP-specific limiter (mcp_bridge.c): only intercepts "mcp:<id>:<tool>" remote calls,
 *    limit from PICO_AGENT_MCP_RATE_PER_MIN (default 30/min), returning structured
 *    mcp_rate_limited on excess (design sections 5 / 9).
 *
 * Both instances share the same component semantics but have independent counts: MCP calls are
 * constrained by both the global limit and the MCP-specific limit.
 */

#define AI_RATE_LIMIT_MAX_USERS 256 /**< maximum number of users tracked by an LRU instance (evicts oldest on full table) */

typedef struct ai_rate_limit_s ai_rate_limit_t;

/**
 * @brief Construct a limiter instance (capacity fixed at AI_RATE_LIMIT_MAX_USERS).
 * @return heap-allocated instance; caller releases via ai_rate_limit_free.
 */
ai_rate_limit_t* ai_rate_limit_new(void);

/**
 * @brief Free a limiter instance.
 */
void ai_rate_limit_free(ai_rate_limit_t* rl);

/**
 * @brief Check whether a user is allowed to call in the current minute window; optionally counts if allowed.
 *
 * @param rl            limiter instance
 * @param user_id       user ID (<= 0 passes through without counting)
 * @param limit_per_min per-minute limit (<= 0 disables this limiter, passes through without counting)
 * @param count         true counts one call when allowed; false checks only without counting (second gate)
 * @return true allowed; false rate limited
 */
bool ai_rate_limit_check(ai_rate_limit_t* rl,
                         int64_t          user_id,
                         int              limit_per_min,
                         bool             count);

/**
 * @brief Clear all counters in an instance (mainly for unit tests).
 */
void ai_rate_limit_reset(ai_rate_limit_t* rl);

#ifdef __cplusplus
}
#endif
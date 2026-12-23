#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file token_version_cache.h
 * @brief Process-local short-lived cache for JWT token_version lookups (thread-safe)
 *
 * csilk uses a single-process worker-thread model, so this cache is the **process-wide broadcast invalidation** carrier:
 * once any thread calls tv_cache_invalidate(), all workers' subsequent auth checks immediately go back to the DB.
 * TTL only bounds the staleness window for 'external direct DB modification' (another instance / CLI / manual SQL).
 */

/** Cache hit condition: not expired and found and same version. Caller passes CLOCK_MONOTONIC milliseconds. */
bool tv_cache_try_get(int64_t user_id, int expected_version, int64_t now_ms);

/** Write/overwrite one user entry; expire = now_ms + TV_CACHE_TTL_MS. */
void tv_cache_put(int64_t user_id, int db_version, bool found, int64_t now_ms);

/** Process-wide broadcast invalidation: clear all cached entries for the given user. */
void tv_cache_invalidate(int64_t user_id);

/** For unit tests only: clear the entire cache. */
void tv_cache_reset(void);

#ifdef __cplusplus
}
#endif

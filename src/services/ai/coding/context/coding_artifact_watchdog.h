#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Global artifact storage watchdog (JeikCode artifact_watchdog port).
 *
 * Enforces a GLOBAL capacity ceiling across every per-session artifact
 * directory under the artifact root (`$PICO_AGENT_ARTIFACT_DIR`, default
 * `/tmp/pico-agent-artifacts`):
 *
 * - Hard ceiling 2 GiB: reactive LRU eviction down to the 1.5 GiB target.
 * - Periodic maintenance (default every 3 days): evicts the oldest 30% of
 *   files and removes orphaned empty session directories.
 *
 * Invocation is lazy and cheap: artifact stores bump an atomic counter and
 * the watchdog runs at most once per hour on a dedicated best-effort pass
 * (no background thread; disk walks are bounded and single-shot).
 *
 * Test seams: `PICO_AGENT_ARTIFACT_WATCHDOG_INTERVAL_SEC` overrides the
 * maintenance interval; `coding_artifact_watchdog_run_once` is directly
 * callable from unit tests.
 */

/** @brief Global hard ceiling (bytes): eviction triggers above this. */
#define CODING_ARTIFACT_GLOBAL_MAX_BYTES (2ull * 1024ull * 1024ull * 1024ull)

/** @brief Target capacity (bytes) after emergency eviction. */
#define CODING_ARTIFACT_GLOBAL_TARGET_BYTES (1536ull * 1024ull * 1024ull)

/** @brief Default periodic maintenance interval (seconds): 3 days. */
#define CODING_ARTIFACT_WATCHDOG_INTERVAL_SEC (3 * 86400)

/**
 * @brief Run one best-effort watchdog pass: scan the artifact root, evict
 *        oldest files until under the global target when above the ceiling,
 *        and drop orphaned empty session directories.
 * @param now_ts epoch seconds for the periodic-maintenance decision
 *                (0 = use time(NULL)).
 * @return bytes freed by this pass (0 when nothing was evicted).
 */
long long coding_artifact_watchdog_run_once(time_t now_ts);

/**
 * @brief Lazy trigger from the artifact store hot path: cheap atomic bump;
 *        runs a full pass at most once per hour (and honors the periodic
 *        maintenance interval). Returns bytes freed when a pass ran, else 0.
 */
long long coding_artifact_watchdog_maybe_run(void);

/** @brief Test seam: reset the hour/interval throttle state. */
void coding_artifact_watchdog_reset(void);

#ifdef __cplusplus
}
#endif
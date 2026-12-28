#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Unified stream-timeout policy (JeikCode timeouts.rs port).
 *
 * Transport fields (connect/open) are consumed by the HTTP adapter layer;
 * content phases (ttft/transition/streaming) are consumed by the stream
 * content clock. Heartbeats and observational metadata must NOT reset content
 * deadlines — only business tokens (text / thinking / tool) advance the
 * content clock.
 *
 * Phase limits fall back so a policy that only arms `streaming` still bounds
 * the first-token wait (ttft falls back to streaming; transition falls back
 * to ttft then streaming). 0 disables a phase clock.
 */

typedef enum {
    LOOP_TIMEOUT_PHASE_TTFT = 0,       /**< no business token yet */
    LOOP_TIMEOUT_PHASE_THINKING,       /**< reasoning tokens flowing */
    LOOP_TIMEOUT_PHASE_TRANSITION,     /**< phase switch / long prepare */
    LOOP_TIMEOUT_PHASE_STREAMING,      /**< text/tool tokens flowing */
} loop_timeout_phase_t;

typedef struct {
    int64_t connect_ms;  /**< TCP/TLS connect budget (always > 0) */
    int64_t open_ms;     /**< wait for response headers (never caps the body) */
    int64_t ttft_ms;     /**< first business token; 0 = unbounded */
    int64_t transition_ms; /**< phase transition / long prepare; 0 = unbounded */
    int64_t streaming_ms; /**< sliding window between business tokens; 0 = unbounded */
} loop_timeout_policy_t;

/** @brief Production defaults (gateway three-phase content clocks). */
loop_timeout_policy_t loop_timeout_policy_production(void);

/** @brief Neutral default: content clocks off, transport still bounded. */
loop_timeout_policy_t loop_timeout_policy_unbounded(void);

/**
 * @brief Duration allowed in `phase` (ms), following the fallback chain:
 *        ttft -> streaming; transition -> ttft -> streaming;
 *        thinking/streaming -> streaming -> ttft. 0 when unbounded.
 */
int64_t loop_timeout_phase_limit(const loop_timeout_policy_t* p, loop_timeout_phase_t phase);

/**
 * @brief Adapter byte-idle fuse: the longest content wait, at least `open`.
 *        Heartbeats keep this alive; the content clock is the real guard.
 */
int64_t loop_timeout_idle_watchdog(const loop_timeout_policy_t* p);

/**
 * @brief Pure decision: the request timeout (ms) to arm for one chat call.
 *
 * Combines the adapter's transport timeout, the tightest armed content-phase
 * limit, and the remaining global execution budget (`remaining_ms`, 0 =
 * unlimited). Returns the minimum of all armed bounds.
 */
int64_t loop_timeout_resolve_request_ms(const loop_timeout_policy_t* p,
                                        int64_t                      transport_ms,
                                        int64_t                      remaining_ms);

#ifdef __cplusplus
}
#endif
/**
 * @file loop_timeout_policy.c
 * @brief Unified stream-timeout policy (JeikCode timeouts.rs port).
 *
 * Transport (connect/open) vs content phases (ttft/transition/streaming) with
 * a fallback chain, an idle-watchdog fuse, and a pure request-timeout
 * resolver. pico's stream loop lives in the external csilk-ai adapter, so the
 * content clock itself is enforced by the adapter's timeout_ms; this policy
 * is the single source of truth for WHICH bound to arm and how phases fall
 * back (unit-testable, no I/O).
 */
#include "services/ai/runtime/loop_timeout_policy.h"

#define LOOP_TIMEOUT_DEFAULT_CONNECT_MS (10ll * 1000ll)
#define LOOP_TIMEOUT_DEFAULT_OPEN_MS (240ll * 1000ll)
#define LOOP_TIMEOUT_DEFAULT_TTFT_MS (240ll * 1000ll)
#define LOOP_TIMEOUT_DEFAULT_TRANSITION_MS (360ll * 1000ll)
#define LOOP_TIMEOUT_DEFAULT_STREAMING_MS (360ll * 1000ll)

loop_timeout_policy_t
loop_timeout_policy_production(void)
{
    loop_timeout_policy_t p = {0};
    p.connect_ms = LOOP_TIMEOUT_DEFAULT_CONNECT_MS;
    p.open_ms = LOOP_TIMEOUT_DEFAULT_OPEN_MS;
    p.ttft_ms = LOOP_TIMEOUT_DEFAULT_TTFT_MS;
    p.transition_ms = LOOP_TIMEOUT_DEFAULT_TRANSITION_MS;
    p.streaming_ms = LOOP_TIMEOUT_DEFAULT_STREAMING_MS;
    return p;
}

loop_timeout_policy_t
loop_timeout_policy_unbounded(void)
{
    loop_timeout_policy_t p = {0};
    p.connect_ms = LOOP_TIMEOUT_DEFAULT_CONNECT_MS;
    p.open_ms = LOOP_TIMEOUT_DEFAULT_OPEN_MS;
    p.ttft_ms = 0;
    p.transition_ms = 0;
    p.streaming_ms = 0;
    return p;
}

int64_t
loop_timeout_phase_limit(const loop_timeout_policy_t* p, loop_timeout_phase_t phase)
{
    if (!p) {
        return 0;
    }
    switch (phase) {
    case LOOP_TIMEOUT_PHASE_TTFT:
        return p->ttft_ms > 0 ? p->ttft_ms : p->streaming_ms;
    case LOOP_TIMEOUT_PHASE_TRANSITION:
        if (p->transition_ms > 0) {
            return p->transition_ms;
        }
        return p->ttft_ms > 0 ? p->ttft_ms : p->streaming_ms;
    case LOOP_TIMEOUT_PHASE_THINKING:
    case LOOP_TIMEOUT_PHASE_STREAMING:
    default:
        return p->streaming_ms > 0 ? p->streaming_ms : p->ttft_ms;
    }
}

int64_t
loop_timeout_idle_watchdog(const loop_timeout_policy_t* p)
{
    if (!p) {
        return LOOP_TIMEOUT_DEFAULT_OPEN_MS;
    }
    int64_t m = p->open_ms;
    if (p->ttft_ms > m) {
        m = p->ttft_ms;
    }
    if (p->transition_ms > m) {
        m = p->transition_ms;
    }
    if (p->streaming_ms > m) {
        m = p->streaming_ms;
    }
    return m;
}

int64_t
loop_timeout_resolve_request_ms(const loop_timeout_policy_t* p,
                                int64_t                      transport_ms,
                                int64_t                      remaining_ms)
{
    if (!p) {
        return transport_ms > 0 ? transport_ms : 0;
    }
    int64_t bound = transport_ms > 0 ? transport_ms : loop_timeout_idle_watchdog(p);
    int64_t tightest = loop_timeout_phase_limit(p, LOOP_TIMEOUT_PHASE_TTFT);
    if (tightest > 0 && tightest < bound) {
        bound = tightest;
    }
    int64_t streaming = loop_timeout_phase_limit(p, LOOP_TIMEOUT_PHASE_STREAMING);
    if (streaming > 0 && streaming < bound) {
        bound = streaming;
    }
    if (remaining_ms > 0 && remaining_ms < bound) {
        bound = remaining_ms;
    }
    return bound > 0 ? bound : 0;
}
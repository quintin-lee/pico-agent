#include "services/ai/runtime/loop_timeout_policy.h"

#include <assert.h>
#include <stdio.h>

int
main(void)
{
    /* 1. Production defaults: three-phase content clocks + transport bounds. */
    loop_timeout_policy_t p = loop_timeout_policy_production();
    assert(p.connect_ms == 10000);
    assert(p.open_ms == 240000);
    assert(loop_timeout_phase_limit(&p, LOOP_TIMEOUT_PHASE_TTFT) == 240000);
    assert(loop_timeout_phase_limit(&p, LOOP_TIMEOUT_PHASE_TRANSITION) == 360000);
    assert(loop_timeout_phase_limit(&p, LOOP_TIMEOUT_PHASE_THINKING) == 360000);
    assert(loop_timeout_phase_limit(&p, LOOP_TIMEOUT_PHASE_STREAMING) == 360000);
    assert(loop_timeout_idle_watchdog(&p) == 360000);
    printf("[PASS] production defaults\n");

    /* 2. Unbounded neutral: content clocks off, transport still bounded. */
    loop_timeout_policy_t u = loop_timeout_policy_unbounded();
    assert(u.connect_ms == 10000);
    assert(u.open_ms == 240000);
    assert(loop_timeout_phase_limit(&u, LOOP_TIMEOUT_PHASE_TTFT) == 0);
    assert(loop_timeout_phase_limit(&u, LOOP_TIMEOUT_PHASE_STREAMING) == 0);
    assert(loop_timeout_idle_watchdog(&u) == 240000); /* falls back to open */
    printf("[PASS] unbounded neutral defaults\n");

    /* 3. Fallback chain: streaming-only policy bounds every phase. */
    loop_timeout_policy_t s = {0};
    s.connect_ms = 10000;
    s.open_ms = 240000;
    s.streaming_ms = 50000;
    assert(loop_timeout_phase_limit(&s, LOOP_TIMEOUT_PHASE_TTFT) == 50000);
    assert(loop_timeout_phase_limit(&s, LOOP_TIMEOUT_PHASE_TRANSITION) == 50000);
    assert(loop_timeout_phase_limit(&s, LOOP_TIMEOUT_PHASE_STREAMING) == 50000);
    printf("[PASS] streaming-only fallback chain\n");

    /* 4. Transition fallback: transition -> ttft -> streaming. */
    loop_timeout_policy_t t = {0};
    t.open_ms = 240000;
    t.ttft_ms = 100000;
    t.streaming_ms = 50000;
    assert(loop_timeout_phase_limit(&t, LOOP_TIMEOUT_PHASE_TRANSITION) == 100000);
    t.transition_ms = 200000;
    assert(loop_timeout_phase_limit(&t, LOOP_TIMEOUT_PHASE_TRANSITION) == 200000);
    printf("[PASS] transition fallback chain\n");

    /* 5. Request resolution: tightest of transport / content / remaining. */
    loop_timeout_policy_t r = loop_timeout_policy_production();
    /* transport 100s, content ttft 240s, remaining 60s => 60s wins */
    assert(loop_timeout_resolve_request_ms(&r, 100000, 60000) == 60000);
    /* transport 100s, content ttft 240s, unlimited remaining => 100s wins */
    assert(loop_timeout_resolve_request_ms(&r, 100000, 0) == 100000);
    /* no transport, content ttft 240s => tightest content bound */
    assert(loop_timeout_resolve_request_ms(&r, 0, 0) == 240000);
    printf("[PASS] request timeout resolution\n");

    /* 6. Unbounded policy: transport-only bound. */
    loop_timeout_policy_t ub = loop_timeout_policy_unbounded();
    assert(loop_timeout_resolve_request_ms(&ub, 100000, 0) == 100000);
    assert(loop_timeout_resolve_request_ms(&ub, 0, 0) == 240000); /* idle watchdog = open */
    printf("[PASS] unbounded request resolution\n");

    /* 7. NULL policy is safe. */
    assert(loop_timeout_phase_limit(NULL, LOOP_TIMEOUT_PHASE_TTFT) == 0);
    assert(loop_timeout_idle_watchdog(NULL) == 240000);
    assert(loop_timeout_resolve_request_ms(NULL, 5000, 0) == 5000);
    printf("[PASS] NULL policy safe\n");

    printf("ALL timeout-policy tests PASSED\n");
    return 0;
}
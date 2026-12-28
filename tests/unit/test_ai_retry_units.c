/**
 * @file test_ai_retry_units.c
 * @brief Direct unit tests for runtime error classification, retry limits, Retry-After parsing and backoff math.
 */
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/runtime/loop_retry_priv.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_error_classification(void)
{
    assert(!loop_is_timeout_error_msg(NULL));
    assert(!loop_is_timeout_error_msg(""));
    assert(loop_is_timeout_error_msg("CURL error (28): operation failed"));
    assert(loop_is_timeout_error_msg("request timed out"));
    assert(loop_is_timeout_error_msg("HTTP 504 gateway"));
    assert(!loop_is_timeout_error_msg("connection refused"));

    assert(!loop_retry_priv_is_context_overflow_error_msg(NULL));
    assert(loop_retry_priv_is_context_overflow_error_msg("Error: context_length_exceeded"));
    assert(loop_retry_priv_is_context_overflow_error_msg("Maximum context length exceeded"));
    assert(loop_retry_priv_is_context_overflow_error_msg("Prompt is too long for model"));
    assert(!loop_retry_priv_is_context_overflow_error_msg("plain failure"));

    assert(!loop_retry_priv_is_rate_limit_or_overload_msg(NULL));
    assert(loop_retry_priv_is_rate_limit_or_overload_msg("HTTP 429 Too Many Requests"));
    assert(loop_retry_priv_is_rate_limit_or_overload_msg("status 503"));
    assert(loop_retry_priv_is_rate_limit_or_overload_msg("upstream bad gateway"));
    assert(loop_retry_priv_is_rate_limit_or_overload_msg("service unavailable"));
    assert(!loop_retry_priv_is_rate_limit_or_overload_msg("error 14290"));
    assert(!loop_retry_priv_is_rate_limit_or_overload_msg("error 5020"));

    assert(!loop_retry_priv_is_non_retryable_runtime_error(NULL));
    assert(loop_retry_priv_is_non_retryable_runtime_error("context_length_exceeded"));
    assert(loop_retry_priv_is_non_retryable_runtime_error("HTTP 400 bad request"));
    assert(loop_retry_priv_is_non_retryable_runtime_error("HTTP 401 unauthorized"));
    assert(loop_retry_priv_is_non_retryable_runtime_error("InvalidArgument from upstream"));
    assert(loop_retry_priv_is_non_retryable_runtime_error("Quota exhausted"));
    assert(!loop_retry_priv_is_non_retryable_runtime_error("HTTP 429 rate limit"));
    assert(!loop_retry_priv_is_non_retryable_runtime_error("temporary failure"));
    printf("[PASS] retry/timeout/context/rate-limit/non-retryable classification\n");
}

static void
test_effective_max_retries(void)
{
    unsetenv("PICO_AGENT_MODEL_RETRIES");
    assert(loop_effective_max_retries(NULL) == 5);

    ai_runtime_context_t ctx = {0};
    assert(loop_effective_max_retries(&ctx) == 5);

    setenv("PICO_AGENT_MODEL_RETRIES", "2", 1);
    assert(loop_effective_max_retries(&ctx) == 2);
    setenv("PICO_AGENT_MODEL_RETRIES", "invalid", 1);
    assert(loop_effective_max_retries(&ctx) == 5);
    setenv("PICO_AGENT_MODEL_RETRIES", "-3", 1);
    assert(loop_effective_max_retries(&ctx) == 0);
    setenv("PICO_AGENT_MODEL_RETRIES", "99", 1);
    assert(loop_effective_max_retries(&ctx) == 10);

    ctx.has_max_retries = true;
    ctx.max_retries = -1;
    assert(loop_effective_max_retries(&ctx) == 0);
    ctx.max_retries = 3;
    assert(loop_effective_max_retries(&ctx) == 3);
    ctx.max_retries = 42;
    assert(loop_effective_max_retries(&ctx) == 10);
    unsetenv("PICO_AGENT_MODEL_RETRIES");
    printf("[PASS] explicit and env max retries with clamping\n");
}

static void
test_parse_retry_after(void)
{
    assert(ai_loop_parse_retry_after_ms(NULL) == -1);
    assert(ai_loop_parse_retry_after_ms("") == -1);
    assert(ai_loop_parse_retry_after_ms("no delay hint") == -1);
    assert(ai_loop_parse_retry_after_ms("Retry-After: 2") == 2000);
    assert(ai_loop_parse_retry_after_ms("retry-after=1500 milliseconds") == 1500);
    assert(ai_loop_parse_retry_after_ms("try again in 250ms") == 250);
    assert(ai_loop_parse_retry_after_ms("retry-after: 0.05s") == 100);
    assert(ai_loop_parse_retry_after_ms("wait 120 seconds") == 60000);
    assert(ai_loop_parse_retry_after_ms("Retry-After: 1.5") == 1500);
    assert(ai_loop_parse_retry_after_ms("RETRY AFTER 2 sec please") == 2000);
    printf("[PASS] Retry-After parsing, units and clamp range\n");
}

static void
test_compute_retry_delay(void)
{
    unsetenv("PICO_AGENT_RETRY_BASE_MS");
    assert(ai_loop_compute_retry_delay_ms(0, "transient error", 0.5) == 500);
    assert(ai_loop_compute_retry_delay_ms(1, "transient error", 0.5) == 1000);
    assert(ai_loop_compute_retry_delay_ms(5, "transient error", 0.5) == 15000);
    assert(ai_loop_compute_retry_delay_ms(20, "transient error", 0.5) == 15000);

    assert(ai_loop_compute_retry_delay_ms(0, "HTTP 429 rate limited", 0.5) == 1000);
    assert(ai_loop_compute_retry_delay_ms(5, "HTTP 429 rate limited", 0.5) == 30000);
    assert(ai_loop_compute_retry_delay_ms(0, "HTTP 429 Retry-After: 2", 0.5) == 2000);

    assert(ai_loop_compute_retry_delay_ms(0, "transient error", 0.0) == 400);
    assert(ai_loop_compute_retry_delay_ms(0, "transient error", 1.0) == 600);
    assert(ai_loop_compute_retry_delay_ms(0, "transient error", 5.0) == 600);
    long jittered = ai_loop_compute_retry_delay_ms(0, "transient error", -1.0);
    assert(jittered >= 400 && jittered <= 600);

    setenv("PICO_AGENT_RETRY_BASE_MS", "1000", 1);
    assert(ai_loop_compute_retry_delay_ms(0, "transient error", 0.5) == 1000);
    assert(ai_loop_compute_retry_delay_ms(2, "transient error", 0.5) == 4000);
    setenv("PICO_AGENT_RETRY_BASE_MS", "5", 1);
    assert(ai_loop_compute_retry_delay_ms(0, "transient error", 0.5) == 500);
    setenv("PICO_AGENT_RETRY_BASE_MS", "99999", 1);
    assert(ai_loop_compute_retry_delay_ms(0, "transient error", 0.5) == 500);
    setenv("PICO_AGENT_RETRY_BASE_MS", "10", 1);
    assert(ai_loop_compute_retry_delay_ms(0, "transient error", 0.5) == 10);
    unsetenv("PICO_AGENT_RETRY_BASE_MS");
    printf("[PASS] exponential backoff, caps, Retry-After override, jitter and base env\n");
}

int
main(void)
{
    test_error_classification();
    test_effective_max_retries();
    test_parse_retry_after();
    test_compute_retry_delay();
    printf("ALL ai-retry tests PASSED\n");
    return 0;
}

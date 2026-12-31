/**
 * @file loop_retry_policy.c
 * @brief AI Runtime retry error classification, Retry-After header parsing, and exponential backoff calculation.
 */
#include "services/ai/runtime/loop_retry_priv.h"
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/runtime/loop.h"
#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

bool
loop_is_timeout_error_msg(const char* emsg)
{
    if (!emsg || !emsg[0]) {
        return false;
    }
    return strstr(emsg, "CURL error (28)") != NULL ||
           strstr(emsg, "Timeout was reached") != NULL ||
           strstr(emsg, "Timeout") != NULL ||
           strstr(emsg, "timed out") != NULL ||
           strstr(emsg, "Timed out") != NULL ||
           strstr(emsg, "HTTP 408") != NULL ||
           strstr(emsg, "HTTP 504") != NULL ||
           strstr(emsg, "HTTP 524") != NULL;
}

bool
loop_retry_priv_is_context_overflow_error_msg(const char* emsg)
{
    if (!emsg || !emsg[0]) {
        return false;
    }
    return strcasestr(emsg, "context_length_exceeded") != NULL ||
           strcasestr(emsg, "maximum context length") != NULL ||
           strcasestr(emsg, "too many tokens") != NULL ||
           strcasestr(emsg, "context window") != NULL ||
           strcasestr(emsg, "prompt is too long") != NULL ||
           strcasestr(emsg, "input is too long") != NULL;
}

static bool
msg_has_http_status_code(const char* emsg, int code)
{
    if (!emsg || !emsg[0] || code < 100 || code > 599) {
        return false;
    }
    char needle[8];
    snprintf(needle, sizeof(needle), "%d", code);
    size_t      nlen = strlen(needle);
    const char* p = emsg;
    while ((p = strstr(p, needle)) != NULL) {
        bool left_ok = (p == emsg) || !isdigit((unsigned char)p[-1]);
        bool right_ok = !isdigit((unsigned char)p[nlen]);
        if (left_ok && right_ok) {
            return true;
        }
        p += nlen;
    }
    return false;
}

bool
loop_retry_priv_is_client_oom_error_msg(const char* emsg)
{
    if (!emsg || !emsg[0]) {
        return false;
    }
    /* cm_status_str(CM_ERR_NO_MEMORY) renders exactly "NoMemory"; the message
     * carries no HTTP status prefix because the failure happens inside the
     * adapter before any request reaches the wire. Match the bare token plus
     * the explicit out-of-memory phrasings the adapter may surface. */
    return strcmp(emsg, "NoMemory") == 0 || strcasestr(emsg, "out of memory") != NULL ||
           strcasestr(emsg, "credential length exceeds buffer") != NULL;
}

bool
loop_retry_priv_is_rate_limit_or_overload_msg(const char* emsg)
{
    if (!emsg || !emsg[0]) {
        return false;
    }
    return msg_has_http_status_code(emsg, 429) ||
           msg_has_http_status_code(emsg, 502) ||
           msg_has_http_status_code(emsg, 503) ||
           msg_has_http_status_code(emsg, 504) ||
           msg_has_http_status_code(emsg, 520) ||
           msg_has_http_status_code(emsg, 522) ||
           msg_has_http_status_code(emsg, 523) ||
           msg_has_http_status_code(emsg, 524) ||
           msg_has_http_status_code(emsg, 529) ||
           strcasestr(emsg, "rate limit") != NULL ||
           strcasestr(emsg, "too many requests") != NULL ||
           strcasestr(emsg, "overloaded") != NULL ||
           strcasestr(emsg, "bad gateway") != NULL ||
           strcasestr(emsg, "service unavailable") != NULL ||
           strcasestr(emsg, "gateway timeout") != NULL;
}

static int
loop_retry_max_attempts(void)
{
    const char* env = getenv("PICO_AGENT_MODEL_RETRIES");
    if (env && env[0]) {
        char* end = NULL;
        long  v = strtol(env, &end, 10);
        if (end && end != env && *end == '\0') {
            if (v < 0) {
                return 0;
            }
            if (v > 10) {
                return 10;
            }
            return (int)v;
        }
    }
    return 5;
}

int
loop_effective_max_retries(const ai_runtime_context_t* ctx)
{
    if (ctx && ctx->has_max_retries) {
        if (ctx->max_retries < 0) {
            return 0;
        }
        if (ctx->max_retries > 10) {
            return 10;
        }
        return ctx->max_retries;
    }
    return loop_retry_max_attempts();
}

long
ai_loop_parse_retry_after_ms(const char* emsg)
{
    if (!emsg || !emsg[0]) {
        return -1;
    }
    static const char* const k_prefixes[] = {
        "retry-after:",
        "retry-after=",
        "retry after ",
        "try again in ",
        "wait ",
    };
    for (size_t i = 0; i < sizeof(k_prefixes) / sizeof(k_prefixes[0]); i++) {
        const char* p = strcasestr(emsg, k_prefixes[i]);
        while (p) {
            const char* num = p + strlen(k_prefixes[i]);
            while (*num == ' ' || *num == '\t') {
                num++;
            }
            if (isdigit((unsigned char)*num)) {
                char*  end = NULL;
                double val = strtod(num, &end);
                if (end && end != num && val > 0.0) {
                    while (*end == ' ' || *end == '\t') {
                        end++;
                    }
                    double ms = val * 1000.0;
                    if (strncasecmp(end, "ms", 2) == 0 &&
                        !isalpha((unsigned char)end[2])) {
                        ms = val;
                    } else if (strncasecmp(end, "milliseconds", 12) == 0 ||
                               strncasecmp(end, "millisecond", 11) == 0) {
                        ms = val;
                    } else if (strncasecmp(end, "seconds", 7) == 0 ||
                               strncasecmp(end, "second", 6) == 0 ||
                               strncasecmp(end, "sec", 3) == 0 ||
                               (tolower((unsigned char)end[0]) == 's' &&
                                !isalpha((unsigned char)end[1]))) {
                        ms = val * 1000.0;
                    }
                    if (ms < 100.0) {
                        ms = 100.0;
                    } else if (ms > 60000.0) {
                        ms = 60000.0;
                    }
                    return (long)(ms + 0.5);
                }
            }
            p = strcasestr(p + 1, k_prefixes[i]);
        }
    }
    return -1;
}

long
ai_loop_compute_retry_delay_ms(int attempt, const char* emsg, double jitter_unit)
{
    long        base = 500L;
    const char* env = getenv("PICO_AGENT_RETRY_BASE_MS");
    if (env && env[0]) {
        long v = atol(env);
        if (v >= 10L && v <= 10000L) {
            base = v;
        }
    }
    bool rate_limited = loop_retry_priv_is_rate_limit_or_overload_msg(emsg);
    int  shift = (attempt < 0) ? 0 : (attempt < 5 ? attempt : 5);
    long delay = base * (1L << shift);
    if (rate_limited) {
        delay *= 2L;
    }
    long cap = rate_limited ? 30000L : 15000L;
    if (delay > cap) {
        delay = cap;
    }
    long ra_ms = ai_loop_parse_retry_after_ms(emsg);
    if (ra_ms > 0) {
        if (ra_ms > delay) {
            delay = ra_ms;
        }
        if (delay > 60000L) {
            delay = 60000L;
        }
    }
    double u = jitter_unit;
    if (u < 0.0) {
        static atomic_uint_fast64_t s_jitter_seq = 0;
        uint_fast64_t               seq = atomic_fetch_add(&s_jitter_seq, 1) + 1;
        struct timespec             ts = {0};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t x = (uint64_t)ts.tv_nsec ^ ((uint64_t)ts.tv_sec * 11400714819323198485ULL) ^
                     ((uint64_t)seq * 0x9e3779b97f4a7c15ULL);
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        u = (double)(x & 0xFFFFULL) / 65535.0;
    } else if (u > 1.0) {
        u = 1.0;
    }
    double factor = 0.8 + 0.4 * u;
    long   jittered = (long)((double)delay * factor + 0.5);
    if (jittered < 10L) {
        jittered = 10L;
    }
    return jittered;
}

bool
loop_retry_priv_is_non_retryable_runtime_error(const char* emsg)
{
    if (!emsg || !emsg[0]) {
        return false;
    }
    if (loop_retry_priv_is_context_overflow_error_msg(emsg)) {
        return true;
    }
    static const int k_codes[] = {400, 401, 403, 404, 422};
    for (size_t i = 0; i < sizeof(k_codes) / sizeof(k_codes[0]); i++) {
        if (msg_has_http_status_code(emsg, k_codes[i])) {
            return true;
        }
    }
    static const char* const k_tokens[] = {
        "Auth", "Quota", "Cancelled", "InvalidArgument",
        "Unsupported", "SSRF",
    };
    for (size_t i = 0; i < sizeof(k_tokens) / sizeof(k_tokens[0]); i++) {
        if (strstr(emsg, k_tokens[i]) != NULL) {
            return true;
        }
    }
    return false;
}

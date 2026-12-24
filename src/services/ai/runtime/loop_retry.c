/**
 * @file loop_retry.c
 * @brief AI Runtime error classification, retry backoff, cancellable sleep and global AIMD LLM concurrency gate.
 */
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "common/sse_async.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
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

static bool
is_context_overflow_error_msg(const char* emsg)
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
    size_t nlen = strlen(needle);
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

static bool
is_rate_limit_or_overload_msg(const char* emsg)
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
        long v = strtol(env, &end, 10);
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
    long base = 500L;
    const char* env = getenv("PICO_AGENT_RETRY_BASE_MS");
    if (env && env[0]) {
        long v = atol(env);
        if (v >= 10L && v <= 10000L) {
            base = v;
        }
    }
    bool rate_limited = is_rate_limit_or_overload_msg(emsg);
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
        uint_fast64_t seq = atomic_fetch_add(&s_jitter_seq, 1) + 1;
        struct timespec ts = {0};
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
    long jittered = (long)((double)delay * factor + 0.5);
    if (jittered < 10L) {
        jittered = 10L;
    }
    return jittered;
}


static bool
is_non_retryable_runtime_error(const char* emsg)
{
    if (!emsg || !emsg[0]) {
        return false;
    }
    if (is_context_overflow_error_msg(emsg)) {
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

bool
loop_is_cancelled(volatile bool* cancel_token)
{
    if (cancel_token && *cancel_token) {
        return true;
    }
    if (mf_sse_async_current_is_closed()) {
        if (cancel_token) {
            *cancel_token = true;
        }
        return true;
    }
    return false;
}

static void
loop_sleep_cancelable_ms(long delay_ms, volatile bool* cancel_token)
{
    long remaining = delay_ms;
    while (remaining > 0) {
        if (loop_is_cancelled(cancel_token)) {
            break;
        }
        long chunk = remaining > 50L ? 50L : remaining;
        struct timespec backoff = {.tv_sec = 0, .tv_nsec = chunk * 1000000L};
        nanosleep(&backoff, NULL);
        remaining -= chunk;
    }
}


/* -------------------------------------------------------------------------- */
/* Global LLM concurrency gate and adaptive overload cooldown (AIMD)                                    */
/* -------------------------------------------------------------------------- */

static pthread_mutex_t s_llm_gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_llm_gate_cond = PTHREAD_COND_INITIALIZER;
static int             s_llm_in_flight = 0;
static int             s_llm_configured_limit = 0;
static int             s_llm_effective_limit = 0;
static int             s_llm_consecutive_ok = 0;
static int64_t         s_llm_cooldown_until_ms = 0;

static int64_t
loop_monotonic_ms(void)
{
    struct timespec ts = {0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static int
loop_llm_max_concurrency(void)
{
    const char* env = getenv("PICO_AGENT_MAX_LLM_CONCURRENCY");
    if (env && env[0]) {
        char* end = NULL;
        long  v = strtol(env, &end, 10);
        if (end && end != env && *end == '\0' && v >= 1 && v <= 16) {
            return (int)v;
        }
    }
    return 2;
}

static bool
loop_llm_gate_acquire(volatile bool* cancel_token)
{
    pthread_mutex_lock(&s_llm_gate_lock);
    int cfg_lim = loop_llm_max_concurrency();
    if (s_llm_configured_limit != cfg_lim) {
        s_llm_configured_limit = cfg_lim;
        if (s_llm_effective_limit <= 0 || s_llm_effective_limit > cfg_lim) {
            s_llm_effective_limit = cfg_lim;
        }
    }
    for (;;) {
        if (loop_is_cancelled(cancel_token)) {
            pthread_mutex_unlock(&s_llm_gate_lock);
            return false;
        }
        int64_t now_ms = loop_monotonic_ms();
        bool    cooling = (now_ms < s_llm_cooldown_until_ms);
        int     eff = (s_llm_effective_limit > 0) ? s_llm_effective_limit : cfg_lim;
        if (!cooling && s_llm_in_flight < eff) {
            s_llm_in_flight++;
            pthread_mutex_unlock(&s_llm_gate_lock);
            return true;
        }
        struct timespec absts = {0};
        clock_gettime(CLOCK_REALTIME, &absts);
        absts.tv_nsec += 50000000L;
        if (absts.tv_nsec >= 1000000000L) {
            absts.tv_sec += 1;
            absts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&s_llm_gate_cond, &s_llm_gate_lock, &absts);
    }
}

static void
loop_llm_gate_release(void)
{
    pthread_mutex_lock(&s_llm_gate_lock);
    if (s_llm_in_flight > 0) {
        s_llm_in_flight--;
    }
    pthread_cond_broadcast(&s_llm_gate_cond);
    pthread_mutex_unlock(&s_llm_gate_lock);
}

static void
loop_llm_gate_note_overload(long cooldown_ms)
{
    if (cooldown_ms < 500L) {
        cooldown_ms = 500L;
    } else if (cooldown_ms > 15000L) {
        cooldown_ms = 15000L;
    }
    pthread_mutex_lock(&s_llm_gate_lock);
    s_llm_effective_limit = 1;
    s_llm_consecutive_ok = 0;
    int64_t until = loop_monotonic_ms() + cooldown_ms;
    if (until > s_llm_cooldown_until_ms) {
        s_llm_cooldown_until_ms = until;
    }
    pthread_mutex_unlock(&s_llm_gate_lock);
}

static void
loop_llm_gate_note_success(void)
{
    pthread_mutex_lock(&s_llm_gate_lock);
    s_llm_consecutive_ok++;
    if (s_llm_effective_limit > 0 && s_llm_effective_limit < s_llm_configured_limit &&
        s_llm_consecutive_ok >= 3) {
        s_llm_effective_limit++;
        s_llm_consecutive_ok = 0;
        pthread_cond_broadcast(&s_llm_gate_cond);
    }
    pthread_mutex_unlock(&s_llm_gate_lock);
}

static int
loop_invoke_chat_gated(const loop_exec_env_t*    env,
                       csilk_ai_t*               ai_inst,
                       csilk_ai_chat_request_t*  req,
                       csilk_ai_chat_response_t* out_res,
                       ai_cmodel_chat_ext_t*     ext,
                       volatile bool*            cancel_token)
{
    if (!loop_llm_gate_acquire(cancel_token)) {
        out_res->error_message = strdup("Execution cancelled while waiting for LLM concurrency slot");
        return -1;
    }
    int rc = (env && env->cmodel_client)
                 ? ai_cmodel_client_chat_ex(env->cmodel_client, req, out_res, ext, cancel_token)
                 : csilk_ai_chat(ai_inst, req, out_res);
    loop_llm_gate_release();
    if (rc == 0) {
        loop_llm_gate_note_success();
    } else if (!loop_is_cancelled(cancel_token)) {
        const char* emsg =
            (out_res->error_message && out_res->error_message[0]) ? out_res->error_message : "";
        if (is_rate_limit_or_overload_msg(emsg)) {
            long cd = ai_loop_parse_retry_after_ms(emsg);
            if (cd <= 0) {
                cd = 1500L;
            }
            loop_llm_gate_note_overload(cd);
        }
    }
    return rc;
}

int
loop_chat_with_retry(csilk_ai_t*                   ai_inst,
                     csilk_ai_chat_request_t*      req,
                     csilk_ai_chat_response_t*     out_res,
                     ai_cmodel_chat_ext_t*         ext,
                     ai_runtime_context_t*         ctx,
                     loop_exec_env_t*              env,
                     loop_stream_bridge_t*         bridge,
                     const ai_runtime_callbacks_t* cbs,
                     void*                         user_data,
                     csilk_ai_message_t**          msgs_pptr,
                     size_t*                       mc_ptr,
                     bool                          allow_overflow_compact,
                     int                           max_retries)
{
    volatile bool* cancel_tok = ctx ? ctx->cancel_token : NULL;
    csilk_ai_chat_request_t full_req = *req;
    int rc = loop_invoke_chat_gated(env, ai_inst, req, out_res, ext, cancel_tok);
    int overflow_attempts = 0;
    for (int attempt = 0; rc != 0 && attempt < max_retries; attempt++) {
        /* Any retry invalidates the Responses API incremental chain and falls back to full messages */
        if (env) {
            env->active_response_id[0] = '\0';
            env->chained_msg_idx = 0;
        }
        if (ext) {
            ext->previous_response_id = NULL;
        }
        if (msgs_pptr && *msgs_pptr && mc_ptr) {
            full_req.messages = *msgs_pptr;
            full_req.message_count = *mc_ptr;
            *req = full_req;
        }
        const char* emsg =
            (out_res->error_message && out_res->error_message[0]) ? out_res->error_message : "";
        if ((bridge && bridge->accumulated_len > 0) || loop_is_cancelled(cancel_tok)) {
            break;
        }
        if (allow_overflow_compact && overflow_attempts < 2 && msgs_pptr && *msgs_pptr && mc_ptr &&
            is_context_overflow_error_msg(emsg)) {
            overflow_attempts++;
            size_t old_mc = *mc_ptr;
            size_t tok_before = coding_compact_estimate_ai_messages_tokens(*msgs_pptr, old_mc);
            size_t bytes_saved = 0;
            size_t keep_micro = (overflow_attempts == 1) ? 2 : 0;
            size_t pruned =
                coding_compact_micro_ai_messages(*msgs_pptr, old_mc, keep_micro, 512, &bytes_saved);

            coding_compact_options_t copts;
            coding_compact_options_init(&copts);
            copts.trigger = CODING_COMPACT_TRIGGER_OVERFLOW;
            copts.provider = (env && env->prov && env->prov->id[0]) ? env->prov->id
                                                                    : (ctx ? ctx->provider_id : NULL);
            copts.model = (env && env->model) ? env->model : (ctx ? ctx->model_name : NULL);
            copts.workspace_root = ctx ? ctx->workspace_root : NULL;
            copts.session_id = ctx ? ctx->compact_session_id : NULL;
            copts.active_plan_json = ctx ? ctx->active_plan_json : NULL;
            copts.context_window = ctx ? ctx->context_window : 0;
            copts.keep_min_messages = (overflow_attempts == 1) ? 2 : 1;
            copts.allow_llm = (overflow_attempts == 1);
            copts.run_hooks = true;
            copts.cancel_token = ctx ? ctx->cancel_token : NULL;

            coding_compact_result_t cres;
            (void)coding_compact_ai_messages(msgs_pptr, mc_ptr, &copts, &cres);
            size_t tok_after = coding_compact_estimate_ai_messages_tokens(*msgs_pptr, *mc_ptr);
            if (overflow_attempts == 1 && tok_before > 0 &&
                tok_after > (tok_before * 85) / 100) {
                size_t extra_saved = 0;
                size_t extra_pruned =
                    coding_compact_micro_ai_messages(*msgs_pptr, *mc_ptr, 0, 8192, &extra_saved);
                if (extra_pruned > 0) {
                    pruned += extra_pruned;
                    tok_after = coding_compact_estimate_ai_messages_tokens(*msgs_pptr, *mc_ptr);
                }
            }
            if (!cres.compacted && pruned == 0 && *mc_ptr == old_mc && tok_after >= tok_before) {
                coding_compact_result_free(&cres);
                break;
            }
            if (cres.compacted && env) {
                env->had_full_compact = true;
                snprintf(env->last_compact_trigger,
                         sizeof(env->last_compact_trigger),
                         "%s",
                         cres.trigger_name);
                snprintf(env->last_compact_strategy,
                         sizeof(env->last_compact_strategy),
                         "%s",
                         cres.strategy_name);
                env->last_compact_messages = cres.messages_compacted;
                env->last_compact_tokens_before = tok_before;
                env->last_compact_tokens_after = tok_after;
            }
            if (ctx) {
                ctx->stats.last_prompt_tokens = 0;
                ctx->stats.last_cached_tokens = 0;
            }
            if (cbs && cbs->on_compact) {
                cbs->on_compact("overflow",
                                cres.compacted ? cres.strategy_name : "micro",
                                cres.compacted ? cres.messages_compacted : pruned,
                                tok_before,
                                tok_after,
                                cres.summary,
                                user_data);
            }
            coding_compact_result_free(&cres);
            if (cbs && cbs->on_retry) {
                cbs->on_retry(
                    attempt + 1, max_retries, 0, "context overflow — compacted history", user_data);
            }
            if (bridge && bridge->thinking_accumulated) {
                bridge->thinking_accumulated[0] = '\0';
                bridge->thinking_accumulated_len = 0;
            }
            req->messages = *msgs_pptr;
            req->message_count = *mc_ptr;
            full_req.messages = *msgs_pptr;
            full_req.message_count = *mc_ptr;
            csilk_ai_chat_response_free(out_res);
            memset(out_res, 0, sizeof(*out_res));
            rc = loop_invoke_chat_gated(env, ai_inst, req, out_res, ext, cancel_tok);
            continue;
        }
        if (is_non_retryable_runtime_error(emsg)) {
            break;
        }
        long delay_ms = ai_loop_compute_retry_delay_ms(attempt, emsg, -1.0);
        if (cbs && cbs->on_retry) {
            cbs->on_retry(attempt + 1, max_retries, (int)delay_ms, emsg, user_data);
        }
        if (bridge && bridge->thinking_accumulated) {
            bridge->thinking_accumulated[0] = '\0';
            bridge->thinking_accumulated_len = 0;
        }
        csilk_ai_chat_response_free(out_res);
        memset(out_res, 0, sizeof(*out_res));
        loop_sleep_cancelable_ms(delay_ms, cancel_tok);
        if (loop_is_cancelled(cancel_tok)) {
            break;
        }
        rc = loop_invoke_chat_gated(env, ai_inst, req, out_res, ext, cancel_tok);
    }
    return rc;
}

/* -------------------------------------------------------------------------- */
/* Main Agent loop                                                                */
/* -------------------------------------------------------------------------- */


/**
 * @file loop_convergence.c
 * @brief AI Runtime 主循环：Agent 循环状态机、预算收敛调用、部分文本持久化、
 *        同步执行入口 (ai_runtime_execute / ai_runtime_run_loop)。
 */
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/fast_json.h"
#include "services/ai/runtime/session.h"
#include "services/ai/memory/memory.h"
#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/summary.h"
#include "services/ai/policy/policy.h"
#include "services/ai/coding/coding_compact.h"
#include "services/ai/coding/coding_types.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/mcp/mcp_bridge.h"
#include "services/ai/ai_tools.h"
#include "services/ai/ai_service.h"
#include "domain/ai/rules.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "infrastructure/repositories/skill_repo_impl.h"
#include "common/db.h"
#include "common/sse_async.h"
#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* -------------------------------------------------------------------------- */
/* 预算收敛调用                                                                 */
/* -------------------------------------------------------------------------- */

int
loop_effective_max_tokens(bool is_openai_driver, int requested_max_tokens)
{
    /* cmod v0.1.0 serializes max_tokens / max_completion_tokens as integer
     * via yyjson_mut_obj_add_int(), so OpenAI-compatible drivers no longer
     * need the legacy csilk v1.4.0 float-format workaround. */
    (void)is_openai_driver;
    return requested_max_tokens > 0 ? requested_max_tokens : 0;
}

static int loop_retry_max_attempts(void);
static int loop_effective_max_retries(const ai_runtime_context_t* ctx);
static bool loop_append_user_notice(csilk_ai_message_t** msgs_ptr, size_t* mc_ptr, const char* text);
static int loop_chat_with_retry(csilk_ai_t*                   ai_inst,
                                csilk_ai_chat_request_t*      req,
                                csilk_ai_chat_response_t*     out_res,
                                ai_runtime_context_t*         ctx,
                                const loop_exec_env_t*        env,
                                loop_stream_bridge_t*         bridge,
                                const ai_runtime_callbacks_t* cbs,
                                void*                         user_data,
                                csilk_ai_message_t**          msgs_pptr,
                                size_t*                       mc_ptr,
                                bool                          allow_overflow_compact,
                                int                           max_retries);

bool
loop_execute_budget_wrap(csilk_db_pool_t*              pool,
                         ai_runtime_context_t*         ctx,
                         const loop_exec_env_t*        env,
                         csilk_ai_t*                   ai_inst,
                         const char*                   model,
                         bool                          is_openai_driver,
                         csilk_ai_message_t**          msgs_pptr,
                         size_t*                       mc_ptr,
                         int                           http_timeout_ms,
                         double                        eff_price_in,
                         double                        eff_price_out,
                         const char*                   limit_reason,
                         loop_stream_bridge_t*         bridge,
                         csilk_json_t*                 tc_record,
                         const ai_runtime_callbacks_t* cbs,
                         void*                         user_data,
                         ai_runtime_status_t*          status)
{
    /* 取消已置位时跳过收敛调用，避免在已取消状态下仍发起额外模型请求 */
    if (!msgs_pptr || !mc_ptr || (ctx->cancel_token && *(ctx->cancel_token))) {
        return false;
    }
    if (bridge->accumulated) {
        bridge->accumulated[0] = '\0';
        bridge->accumulated_len = 0;
    }
    if (bridge->thinking_accumulated) {
        bridge->thinking_accumulated[0] = '\0';
        bridge->thinking_accumulated_len = 0;
    }
    char wrap_notice[768];
    snprintf(wrap_notice,
             sizeof(wrap_notice),
             "[Runtime notice] Execution limit reached (%s). Tools are now disabled for this final "
             "response. Do NOT attempt any tool calls. Concisely summarize: (1) what you have "
             "inspected or completed so far, (2) what remains unfinished, and (3) concrete next "
             "steps so the user can continue.",
             (limit_reason && limit_reason[0]) ? limit_reason : "execution budget reached");
    (void)loop_append_user_notice(msgs_pptr, mc_ptr, wrap_notice);

    csilk_ai_chat_request_t wrap_req = {
        .model = model,
        .messages = *msgs_pptr,
        .message_count = *mc_ptr,
        .temperature = ctx->temperature,
        .top_p = ctx->top_p,
        .max_tokens = loop_effective_max_tokens(is_openai_driver, ctx->max_tokens),
        .stream = (!ctx->disable_stream && cbs && cbs->on_text_chunk) ? 1 : 0,
        .on_chunk = loop_stream_on_text_chunk,
        .on_reasoning_chunk = loop_stream_on_thinking_chunk,
        .user_data = bridge,
        .tools = NULL,
        .tool_count = 0,
        .tool_choice = NULL,
        .reasoning_effort = ctx->reasoning_effort[0] ? ctx->reasoning_effort : NULL,
        .has_enable_thinking = ctx->has_enable_thinking,
        .enable_thinking = ctx->enable_thinking,
        .timeout_ms = http_timeout_ms,
    };
    csilk_ai_chat_response_t wrap_res = {0};
    int                      wrap_max_retries = loop_effective_max_retries(ctx);
    if (wrap_max_retries > 2) {
        wrap_max_retries = 2;
    }
    int wrap_rc = loop_chat_with_retry(ai_inst,
                                       &wrap_req,
                                       &wrap_res,
                                       ctx,
                                       env,
                                       bridge,
                                       cbs,
                                       user_data,
                                       msgs_pptr,
                                       mc_ptr,
                                       true,
                                       wrap_max_retries);
    double                   wrap_cost = 0.0;
    mf_ai_rule_calculate_token_cost(wrap_res.prompt_tokens,
                                    wrap_res.completion_tokens,
                                    eff_price_in,
                                    eff_price_out,
                                    &wrap_cost);
    ai_runtime_limits_record_tokens(
        &ctx->stats, wrap_res.prompt_tokens, wrap_res.completion_tokens, wrap_cost);
    const char* wrap_text =
        (wrap_res.content && wrap_res.content[0]) ? wrap_res.content : bridge->accumulated;

    /* 思考模型在收敛调用时可能仅输出 reasoning_content 而无正文；关闭 thinking 重试一次 */
    if (wrap_rc == 0 && (!wrap_text || !wrap_text[0]) &&
        !(ctx->cancel_token && *(ctx->cancel_token))) {
        csilk_ai_chat_response_free(&wrap_res);
        memset(&wrap_res, 0, sizeof(wrap_res));
        if (bridge->accumulated) {
            bridge->accumulated[0] = '\0';
            bridge->accumulated_len = 0;
        }
        if (bridge->thinking_accumulated) {
            bridge->thinking_accumulated[0] = '\0';
            bridge->thinking_accumulated_len = 0;
        }
        wrap_req.messages = *msgs_pptr;
        wrap_req.message_count = *mc_ptr;
        wrap_req.has_enable_thinking = true;
        wrap_req.enable_thinking = false;
        wrap_req.reasoning_effort = NULL;
        wrap_rc = loop_chat_with_retry(ai_inst,
                                       &wrap_req,
                                       &wrap_res,
                                       ctx,
                                       env,
                                       bridge,
                                       cbs,
                                       user_data,
                                       msgs_pptr,
                                       mc_ptr,
                                       true,
                                       1);
        double retry_cost = 0.0;
        mf_ai_rule_calculate_token_cost(wrap_res.prompt_tokens,
                                        wrap_res.completion_tokens,
                                        eff_price_in,
                                        eff_price_out,
                                        &retry_cost);
        ai_runtime_limits_record_tokens(
            &ctx->stats, wrap_res.prompt_tokens, wrap_res.completion_tokens, retry_cost);
        wrap_text =
            (wrap_res.content && wrap_res.content[0]) ? wrap_res.content : bridge->accumulated;
    }

    bool success = false;
    if (wrap_rc == 0 && wrap_text && wrap_text[0]) {
        if (!wrap_req.stream && cbs && cbs->on_text_chunk) {
            cbs->on_text_chunk(wrap_text, user_data);
        }
        snprintf(ctx->stats.finish_reason, sizeof(ctx->stats.finish_reason), "budget");
        ai_runtime_status_set(status, AI_RUNTIME_ERR_OK, "OK", NULL);
        const char* mem_refs_s =
            ctx->metadata ? csilk_json_get_string(ctx->metadata, "_memory_refs_json") : NULL;
        loop_persist_assistant_message(
            pool,
            ctx->session_id,
            model,
            wrap_text,
            (bridge->thinking_accumulated && bridge->thinking_accumulated[0])
                ? bridge->thinking_accumulated
                : NULL,
            tc_record,
            mem_refs_s,
            cbs,
            user_data);
        success = true;
    }
    csilk_ai_chat_response_free(&wrap_res);
    return success;
}

static bool
is_timeout_error_msg(const char* emsg)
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

static int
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
loop_tool_result_is_error(const char* content)
{
    if (!content || !content[0]) {
        return false;
    }
    if (strstr(content, "\"error\"") != NULL) {
        return true;
    }
    const char* ec = strstr(content, "\"exit_code\":");
    if (ec) {
        ec += strlen("\"exit_code\":");
        while (*ec == ' ' || *ec == '\t') {
            ec++;
        }
        if (*ec != '0' || isdigit((unsigned char)ec[1])) {
            return true;
        }
    }
    return false;
}

static uint64_t
loop_turn_calls_signature(const csilk_ai_tool_call_t* calls, size_t n_calls)
{
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n_calls; i++) {
        const char* p = calls[i].name ? calls[i].name : "";
        while (*p) {
            h ^= (unsigned char)*p++;
            h *= 1099511628211ULL;
        }
        h ^= 0x1e;
        h *= 1099511628211ULL;
        p = calls[i].arguments ? calls[i].arguments : "";
        while (*p) {
            h ^= (unsigned char)*p++;
            h *= 1099511628211ULL;
        }
        h ^= 0x1f;
        h *= 1099511628211ULL;
    }
    return h;
}

static bool
loop_append_user_notice(csilk_ai_message_t** msgs_ptr, size_t* mc_ptr, const char* text)
{
    if (!msgs_ptr || !mc_ptr || !text || !text[0]) {
        return false;
    }
    csilk_ai_message_t* grown =
        (csilk_ai_message_t*)realloc(*msgs_ptr, sizeof(csilk_ai_message_t) * (*mc_ptr + 1));
    if (!grown) {
        return false;
    }
    char* copy = strdup(text);
    if (!copy) {
        *msgs_ptr = grown;
        return false;
    }
    *msgs_ptr = grown;
    (*msgs_ptr)[(*mc_ptr)++] = (csilk_ai_message_t){
        .role = "user",
        .content = copy,
        .tool_call_id = NULL,
        .tool_calls = NULL,
        .tool_call_count = 0,
    };
    return true;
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

static bool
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

static void
loop_maybe_compact_mid_turn(ai_runtime_context_t*         ctx,
                            loop_exec_env_t*              env,
                            int*                          full_compacts_done,
                            const ai_runtime_callbacks_t* cbs,
                            void*                         user_data)
{
    if (!ctx || !env || !env->msgs || env->mc == 0 || !ctx->enable_coding_tools) {
        return;
    }
    int pct_th = coding_compact_resolve_threshold_pct(ctx->auto_compact_pct);
    if (pct_th < 0) {
        return;
    }
    int    ctx_win = coding_compact_resolve_context_window_for_model(
        ctx->context_window, env->model ? env->model : ctx->model_name);
    size_t est_tok = coding_compact_estimate_ai_messages_tokens(env->msgs, env->mc);
    size_t eff_tok = coding_compact_effective_context_tokens(est_tok, ctx->stats.last_prompt_tokens);

    size_t byte_th = 120 * 1024;
    const char* env_th = getenv("PICO_AGENT_COMPACT_BYTES");
    if (env_th && env_th[0]) {
        long v = atol(env_th);
        if (v >= 8192) {
            byte_th = (size_t)v;
        }
    }
    size_t total_bytes = 0;
    for (size_t i = 0; i < env->mc; i++) {
        if (env->msgs[i].content) {
            total_bytes += strlen(env->msgs[i].content);
        }
    }

    int soft_pct = (pct_th > 20) ? (pct_th - 15) : 50;
    if (eff_tok >= (size_t)ctx_win * (size_t)soft_pct / 100 || total_bytes > byte_th) {
        size_t bytes_saved = 0;
        size_t pruned = coding_compact_micro_ai_messages(env->msgs, env->mc, 6, 1024, &bytes_saved);
        if (pruned > 0) {
            size_t new_est = coding_compact_estimate_ai_messages_tokens(env->msgs, env->mc);
            ctx->stats.last_prompt_tokens =
                coding_compact_adjust_prompt_tokens(ctx->stats.last_prompt_tokens, est_tok, new_est);
            if (cbs && cbs->on_compact) {
                cbs->on_compact("mid_turn", "micro", pruned, est_tok, new_est, NULL, user_data);
            }
            est_tok = new_est;
            eff_tok = coding_compact_effective_context_tokens(est_tok, ctx->stats.last_prompt_tokens);
        }
    }

    if (eff_tok >= (size_t)ctx_win * (size_t)pct_th / 100 &&
        full_compacts_done && *full_compacts_done < 3) {
        coding_compact_options_t copts;
        coding_compact_options_init(&copts);
        copts.trigger = CODING_COMPACT_TRIGGER_MID_TURN;
        copts.provider = (env->prov && env->prov->id[0]) ? env->prov->id : ctx->provider_id;
        copts.model = env->model ? env->model : ctx->model_name;
        copts.workspace_root = ctx->workspace_root;
        copts.session_id = ctx->compact_session_id;
        copts.active_plan_json = ctx->active_plan_json;
        copts.context_window = ctx_win;
        copts.auto_compact_pct = pct_th;
        copts.keep_min_messages = 4;
        copts.allow_llm = true;
        copts.run_hooks = true;
        copts.cancel_token = ctx->cancel_token;

        coding_compact_result_t cres;
        if (coding_compact_ai_messages(&env->msgs, &env->mc, &copts, &cres) == 0 && cres.compacted) {
            (*full_compacts_done)++;
            ctx->stats.last_prompt_tokens = 0;
            if (cbs && cbs->on_compact) {
                cbs->on_compact(cres.trigger_name,
                                cres.strategy_name,
                                cres.messages_compacted,
                                cres.tokens_before,
                                cres.tokens_after,
                                cres.summary,
                                user_data);
            }
        }
        coding_compact_result_free(&cres);
    }
}

/* -------------------------------------------------------------------------- */
/* 全局 LLM 并发闸门与自适应过载冷却（AIMD）                                    */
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
                       volatile bool*            cancel_token)
{
    if (!loop_llm_gate_acquire(cancel_token)) {
        out_res->error_message = strdup("Execution cancelled while waiting for LLM concurrency slot");
        return -1;
    }
    int rc = (env && env->cmodel_client)
                 ? ai_cmodel_client_chat(env->cmodel_client, req, out_res, cancel_token)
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

static int
loop_chat_with_retry(csilk_ai_t*                   ai_inst,
                     csilk_ai_chat_request_t*      req,
                     csilk_ai_chat_response_t*     out_res,
                     ai_runtime_context_t*         ctx,
                     const loop_exec_env_t*        env,
                     loop_stream_bridge_t*         bridge,
                     const ai_runtime_callbacks_t* cbs,
                     void*                         user_data,
                     csilk_ai_message_t**          msgs_pptr,
                     size_t*                       mc_ptr,
                     bool                          allow_overflow_compact,
                     int                           max_retries)
{
    volatile bool* cancel_tok = ctx ? ctx->cancel_token : NULL;
    int rc = loop_invoke_chat_gated(env, ai_inst, req, out_res, cancel_tok);
    int overflow_attempts = 0;
    for (int attempt = 0; rc != 0 && attempt < max_retries; attempt++) {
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
            size_t pruned =
                coding_compact_micro_ai_messages(*msgs_pptr, old_mc, 4, 256, &bytes_saved);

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
            if (!cres.compacted && pruned == 0 && *mc_ptr == old_mc && tok_after >= tok_before) {
                coding_compact_result_free(&cres);
                break;
            }
            if (ctx) {
                ctx->stats.last_prompt_tokens = 0;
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
            csilk_ai_chat_response_free(out_res);
            memset(out_res, 0, sizeof(*out_res));
            rc = loop_invoke_chat_gated(env, ai_inst, req, out_res, cancel_tok);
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
        rc = loop_invoke_chat_gated(env, ai_inst, req, out_res, cancel_tok);
    }
    return rc;
}

/* -------------------------------------------------------------------------- */
/* 主 Agent 循环                                                                */
/* -------------------------------------------------------------------------- */

ai_runtime_status_t
ai_runtime_execute_stream(csilk_db_pool_t*              pool,
                          ai_runtime_context_t*         ctx,
                          const ai_runtime_callbacks_t* cbs,
                          void*                         user_data)
{
    ai_runtime_status_t status = {0};

    /* 1. 环境准备 (参数验证、大模型驱动初始化、工具组装、消息准备、链路追踪初始化) */
    loop_exec_env_t env;
    status = loop_prepare_env(ctx, cbs, user_data, &env);
    if (status.code != AI_RUNTIME_ERR_OK) {
        return status;
    }

    loop_stream_bridge_t bridge = {
        .cbs = cbs,
        .user_data = user_data,
        .cancel_token = ctx->cancel_token,
        .accumulated = NULL,
        .accumulated_len = 0,
        .accumulated_cap = 0,
        .thinking_accumulated = NULL,
        .thinking_accumulated_len = 0,
        .thinking_accumulated_cap = 0,
    };

    /* 工具调用持久化记录 */
    csilk_json_t* tc_record = csilk_json_array();

    struct timespec start_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);

    int max_turns = (ctx->limits.max_iterations > 0) ? ctx->limits.max_iterations : 10;
    if (ctx->enable_coding_tools) {
        if (ctx->limits.max_iterations <= 0 || ctx->limits.max_iterations == 10) {
            max_turns = AI_CODING_DEFAULT_MAX_TURNS;
            ctx->limits.max_iterations = max_turns;
        }
        if (ctx->limits.token_budget == 32768) {
            ctx->limits.token_budget = 0;
        }
        if (ctx->limits.tool_budget == 15) {
            int min_tb = max_turns * 6;
            ctx->limits.tool_budget = min_tb > 120 ? min_tb : 120;
        }
    }
    int got_text = 0;
    int model_call_failed = 0;
    int full_compacts_done = 0;
    int empty_recoveries = 0;
    uint64_t last_err_sig = 0;
    int consecutive_same_err = 0;
    int consecutive_all_err_turns = 0;
    int doom_nudges = 0;
    snprintf(ctx->stats.finish_reason, sizeof(ctx->stats.finish_reason), "stop");

    /* 单次运行内同参工具调用去重表 */
    uint64_t seen_hashes[LOOP_DUP_CALL_SLOTS];
    size_t   seen_count = 0;

    /* Agent 循环核心状态机 */
    while (!got_text && ctx->stats.iterations_done < max_turns) {
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        int64_t elapsed_ms = (now_ts.tv_sec - start_ts.tv_sec) * 1000 +
                             (now_ts.tv_nsec - start_ts.tv_nsec) / 1000000;
        ctx->stats.elapsed_ms = elapsed_ms;

        /* A. 轮次前预算与取消检查 */
        if (!ai_runtime_limits_check_pre_turn(
                &ctx->limits, &ctx->stats, ctx->cancel_token, elapsed_ms, &status)) {
            break;
        }
        if (ctx->enable_coding_tools) {
            loop_maybe_compact_mid_turn(ctx, &env, &full_compacts_done, cbs, user_data);
        }

        /* 重置流式累积缓冲区 */
        if (bridge.accumulated) {
            bridge.accumulated[0] = '\0';
            bridge.accumulated_len = 0;
        }
        if (bridge.thinking_accumulated) {
            bridge.thinking_accumulated[0] = '\0';
            bridge.thinking_accumulated_len = 0;
        }

        /* B. 构建大模型调用请求 */
        csilk_ai_chat_request_t req = {
            .model = env.model,
            .messages = env.msgs,
            .message_count = env.mc,
            .temperature = ctx->temperature,
            .top_p = ctx->top_p,
            .max_tokens = loop_effective_max_tokens(env.is_openai_driver, ctx->max_tokens),
            .stream = (!ctx->disable_stream && cbs && cbs->on_text_chunk) ? 1 : 0,
            .on_chunk = loop_stream_on_text_chunk,
            .on_reasoning_chunk = loop_stream_on_thinking_chunk,
            .user_data = &bridge,
            .tools = (csilk_ai_tool_t*)env.tools,
            .tool_count = env.tool_count,
            .tool_choice = "auto",
            .reasoning_effort = ctx->reasoning_effort[0] ? ctx->reasoning_effort : NULL,
            .has_enable_thinking = ctx->has_enable_thinking,
            .enable_thinking = ctx->enable_thinking,
            .timeout_ms = env.http_timeout_ms,
        };

        csilk_ai_chat_response_t ai_res = {0};
        int                      rc = loop_chat_with_retry(env.ai_inst,
                                                           &req,
                                                           &ai_res,
                                                           ctx,
                                                           &env,
                                                           &bridge,
                                                           cbs,
                                                           user_data,
                                                           &env.msgs,
                                                           &env.mc,
                                                           true,
                                                           loop_effective_max_retries(ctx));

        /* 记录 Token 消耗与费用
         * 流式模式下部分驱动不报告 usage；用累积缓冲区长度估算 token 兜底预算 */
        int est_prompt = ai_res.prompt_tokens;
        int est_completion = ai_res.completion_tokens;
        if (req.stream && est_completion == 0 &&
            (bridge.accumulated_len > 0 || bridge.thinking_accumulated_len > 0)) {
            /* 粗略估算：英文约 4 chars/token，中文约 1.5 chars/token，取保守 2.5 */
            est_completion = (int)((bridge.accumulated_len + bridge.thinking_accumulated_len) / 2 + 1);
        }
        double step_cost = 0.0;
        mf_ai_rule_calculate_token_cost(
            est_prompt, est_completion, env.eff_price_in, env.eff_price_out, &step_cost);
        ai_runtime_limits_record_tokens(
            &ctx->stats, est_prompt, est_completion, step_cost);

        /* 客户端断开或用户主动取消 → 协作取消 */
        if (loop_is_cancelled(ctx->cancel_token)) {
            ai_runtime_status_set(&status,
                                  AI_RUNTIME_ERR_CANCELLED,
                                  "Execution cancelled",
                                  "Cancellation requested");
            csilk_ai_chat_response_free(&ai_res);
            break;
        }

        if (rc != 0) {
            const char* emsg = (ai_res.error_message && ai_res.error_message[0])
                                   ? ai_res.error_message
                                   : "AI model invocation error";
            int         timed_out = is_timeout_error_msg(emsg);
            ai_runtime_status_set(&status,
                                  timed_out ? AI_RUNTIME_ERR_TIMEOUT : AI_RUNTIME_ERR_MODEL,
                                  timed_out ? "AI model request timed out"
                                            : "AI model request failed",
                                  emsg);
            model_call_failed = 1;
            csilk_ai_chat_response_free(&ai_res);
            break;
        }

        /* 触发异步摘要 */
        ai_summary_maybe_trigger(pool, ctx);

        /* C. 模型输出最终文本（无后续工具调用） */
        if (ai_res.tool_call_count == 0) {
            const char* final_text = (ai_res.content && ai_res.content[0])
                                         ? ai_res.content
                                         : (bridge.accumulated ? bridge.accumulated : "");
            const char* final_thinking =
                (bridge.thinking_accumulated && bridge.thinking_accumulated[0])
                    ? bridge.thinking_accumulated
                    : (ai_res.reasoning_content ? ai_res.reasoning_content : NULL);
            if ((!final_text || !final_text[0]) && ctx->stats.iterations_done > 0 &&
                empty_recoveries < 1 && ctx->stats.iterations_done + 1 < max_turns &&
                !(ctx->cancel_token && *(ctx->cancel_token))) {
                empty_recoveries++;
                (void)loop_append_user_notice(
                    &env.msgs,
                    &env.mc,
                    "The previous turn returned an empty response after tool execution. "
                    "Please provide a concise final answer based on the tool outputs above.");
                csilk_ai_chat_response_free(&ai_res);
                ctx->stats.iterations_done++;
                continue;
            }
            if (!req.stream && cbs) {
                if (final_thinking && final_thinking[0] && cbs->on_thinking_chunk) {
                    cbs->on_thinking_chunk(final_thinking, user_data);
                }
                if (final_text && final_text[0] && cbs->on_text_chunk) {
                    cbs->on_text_chunk(final_text, user_data);
                }
            }
            const char* mem_refs_s =
                ctx->metadata ? csilk_json_get_string(ctx->metadata, "_memory_refs_json") : NULL;
            loop_persist_assistant_message(pool,
                                           ctx->session_id,
                                           env.model,
                                           final_text,
                                           final_thinking,
                                           tc_record,
                                           mem_refs_s,
                                           cbs,
                                           user_data);
            if (pool && ctx->user_id > 0 && ctx->session_id > 0) {
                int64_t lid = ctx->metadata ? db_get_int(ctx->metadata, "ledger_id") : 0;
                ai_memory_distill_maybe_trigger(pool, ctx->user_id, ctx->session_id, lid);
                ai_summary_maybe_trigger_topic(pool, ctx);
            }
            ai_runtime_status_set(&status, AI_RUNTIME_ERR_OK, "OK", NULL);
            csilk_ai_chat_response_free(&ai_res);
            got_text = 1;
            break;
        }

        /* D. 处理工具调用（Function Calling） */
        if (!ai_runtime_limits_check_tool_budget(
                &ctx->limits, &ctx->stats, (int)ai_res.tool_call_count, &status)) {
            csilk_ai_chat_response_free(&ai_res);
            break;
        }

        /* 追加 assistant 消息（包含 tool_calls） */
        size_t       n_calls = ai_res.tool_call_count;
        const size_t asst_idx = loop_append_assistant_tool_message(
            &env.msgs, &env.mc, ai_res.content, ai_res.tool_calls, n_calls);
        if (asst_idx == (size_t)-1) {
            ai_runtime_status_set(
                &status, AI_RUNTIME_ERR_TOOL, "Out of memory appending tool message", NULL);
            csilk_ai_chat_response_free(&ai_res);
            break;
        }

        size_t mc_before_dispatch = env.mc;
        loop_dispatch_mixed_tools(pool,
                                  ctx,
                                  env.msgs[asst_idx].tool_calls,
                                  n_calls,
                                  env.trace,
                                  cbs,
                                  user_data,
                                  tc_record,
                                  seen_hashes,
                                  &seen_count,
                                  &env.msgs,
                                  &env.mc);

        size_t appended_tool_msgs = (env.mc > mc_before_dispatch) ? (env.mc - mc_before_dispatch) : 0;
        if (appended_tool_msgs > 0 && !(ctx->cancel_token && *(ctx->cancel_token))) {
            size_t err_cnt = 0;
            for (size_t k = mc_before_dispatch; k < env.mc; k++) {
                if (loop_tool_result_is_error(env.msgs[k].content)) {
                    err_cnt++;
                }
            }
            if (err_cnt == appended_tool_msgs) {
                consecutive_all_err_turns++;
                uint64_t sig = loop_turn_calls_signature(env.msgs[asst_idx].tool_calls, n_calls);
                if (sig == last_err_sig) {
                    consecutive_same_err++;
                } else {
                    last_err_sig = sig;
                    consecutive_same_err = 1;
                }
            } else {
                consecutive_all_err_turns = 0;
                consecutive_same_err = 0;
                last_err_sig = 0;
            }
            if ((consecutive_same_err >= 3 || consecutive_all_err_turns >= 5) && doom_nudges < 2) {
                doom_nudges++;
                consecutive_same_err = 0;
                consecutive_all_err_turns = 0;
                seen_count = 0;
                (void)loop_append_user_notice(
                    &env.msgs,
                    &env.mc,
                    "[Runtime notice] Multiple consecutive tool calls failed without progress. "
                    "Stop repeating the same failing call, inspect the exact error reason, "
                    "try a different approach, or explain the blocker concisely to the user.");
            }
        }

        csilk_ai_chat_response_free(&ai_res);
        if (cbs && cbs->on_steer_poll && !(ctx->cancel_token && *(ctx->cancel_token))) {
            char steer_buf[4096] = {0};
            if (cbs->on_steer_poll(steer_buf, sizeof(steer_buf), user_data) && steer_buf[0]) {
                if (loop_append_user_notice(&env.msgs, &env.mc, steer_buf)) {
                    seen_count = 0;
                }
            }
        }
        ctx->stats.iterations_done++;
    }

    if (!got_text && status.code == AI_RUNTIME_ERR_OK) {
        char max_detail[256];
        snprintf(max_detail,
                 sizeof(max_detail),
                 "Max turns reached (%d/%d) — reply 'continue' or raise max_turns (--max-turns N / pico-agent config set max_turns N)",
                 ctx->stats.iterations_done,
                 max_turns);
        ai_runtime_status_set(&status,
                              AI_RUNTIME_ERR_TIMEOUT,
                              "Execution finished without final text response",
                              max_detail);
    }

    /* 预算/轮数耗尽 → 追加一次无工具收敛调用 */
    if (!got_text && !model_call_failed &&
        (status.code == AI_RUNTIME_ERR_TIMEOUT || status.code == AI_RUNTIME_ERR_TOOL ||
         status.code == AI_RUNTIME_ERR_CONTEXT_OVERFLOW) &&
        !(ctx->cancel_token && *(ctx->cancel_token))) {
        if (loop_execute_budget_wrap(pool,
                                     ctx,
                                     &env,
                                     env.ai_inst,
                                     env.model,
                                     env.is_openai_driver,
                                     &env.msgs,
                                     &env.mc,
                                     env.http_timeout_ms,
                                     env.eff_price_in,
                                     env.eff_price_out,
                                     status.detail[0] ? status.detail : status.message,
                                     &bridge,
                                     tc_record,
                                     cbs,
                                     user_data,
                                     &status)) {
            got_text = 1;
        }
    }

    /* 被中断/超时轮次的部分 assistant 文本与思考过程持久化 */
    if (!got_text && pool && ctx->session_id > 0 &&
        ((bridge.accumulated && bridge.accumulated[0]) ||
         (bridge.thinking_accumulated && bridge.thinking_accumulated[0])) &&
        (status.code != AI_RUNTIME_ERR_MODEL || (bridge.accumulated && bridge.accumulated[0]))) {
        const char* final_text =
            (bridge.accumulated && bridge.accumulated[0]) ? bridge.accumulated : "[思考已中断]";
        const char* mem_refs_s =
            ctx->metadata ? csilk_json_get_string(ctx->metadata, "_memory_refs_json") : NULL;
        loop_persist_assistant_message(pool,
                                       ctx->session_id,
                                       env.model,
                                       final_text,
                                       bridge.thinking_accumulated,
                                       tc_record,
                                       mem_refs_s,
                                       cbs,
                                       user_data);
        got_text = 1;
    }

    /* 链路追踪结算 */
    loop_finalize_trace(env.trace,
                        env.auto_created_trace,
                        pool,
                        env.eff_price_in,
                        env.eff_price_out,
                        ctx->stats.prompt_tokens,
                        ctx->stats.completion_tokens,
                        &status);

    /* 终态通知 */
    loop_notify_final_status(&status, &ctx->stats, cbs, user_data);

    /* 资源清理 */
    if (bridge.accumulated) {
        free(bridge.accumulated);
    }
    if (bridge.thinking_accumulated) {
        free(bridge.thinking_accumulated);
    }
    csilk_json_free(tc_record);
    loop_cleanup_env(&env);

    return status;
}

/* -------------------------------------------------------------------------- */
/* 同步执行入口                                                                 */
/* -------------------------------------------------------------------------- */

typedef struct {
    char*  content;
    size_t len;
    size_t cap;
} exec_sync_collector_t;

static void
exec_sync_chunk(const char* chunk, void* udata)
{
    if (!chunk || !udata) {
        return;
    }
    exec_sync_collector_t* c = (exec_sync_collector_t*)udata;
    size_t                 clen = strlen(chunk);
    if (c->len + clen + 1 > c->cap) {
        size_t need = c->len + clen + 1;
        size_t ncap = (c->cap == 0) ? (need > 2048 ? need : 2048) : (c->cap * 2 + clen);
        char*  nbuf = (char*)realloc(c->content, ncap);
        if (nbuf) {
            if (c->cap == 0) {
                nbuf[0] = '\0';
            }
            c->content = nbuf;
            c->cap = ncap;
        }
    }
    if (c->content && c->len + clen + 1 <= c->cap) {
        memcpy(c->content + c->len, chunk, clen);
        c->len += clen;
        c->content[c->len] = '\0';
    }
}

typedef struct {
    exec_sync_collector_t*        coll;
    const ai_runtime_callbacks_t* extra;
    void*                         extra_udata;
} exec_extra_ctx_t;

static void
exec_extra_text(const char* chunk, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    exec_sync_chunk(chunk, e->coll);
    if (e->extra && e->extra->on_text_chunk) {
        e->extra->on_text_chunk(chunk, e->extra_udata);
    }
}

static void
exec_extra_thinking(const char* chunk, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_thinking_chunk) {
        e->extra->on_thinking_chunk(chunk, e->extra_udata);
    }
}

static void
exec_extra_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_tool_call) {
        e->extra->on_tool_call(id, name, args_json, e->extra_udata);
    }
}

static void
exec_extra_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_tool_result) {
        e->extra->on_tool_result(id, name, result_json, e->extra_udata);
    }
}

static void
exec_extra_error(const ai_runtime_status_t* status, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_error) {
        e->extra->on_error(status, e->extra_udata);
    }
}

static void
exec_extra_retry(int attempt, int max_retries, int delay_ms, const char* reason, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_retry) {
        e->extra->on_retry(attempt, max_retries, delay_ms, reason, e->extra_udata);
    }
}

static void
exec_extra_done(const ai_runtime_stats_t* stats, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_done) {
        e->extra->on_done(stats, e->extra_udata);
    }
}

static void
exec_extra_persisted(const char* role, int64_t message_id, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_message_persisted) {
        e->extra->on_message_persisted(role, message_id, e->extra_udata);
    }
}

static void
exec_extra_tool_output_chunk(const char* call_id,
                             const char* stream,
                             const char* chunk,
                             void*       udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_tool_output_chunk) {
        e->extra->on_tool_output_chunk(call_id, stream, chunk, e->extra_udata);
    }
}

static int
exec_extra_approval_request(const ai_approval_request_t* req,
                            ai_approval_decision_t*      out_decision,
                            char*                        out_feedback,
                            size_t                       feedback_cap,
                            void*                        udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_approval_request) {
        return e->extra->on_approval_request(
            req, out_decision, out_feedback, feedback_cap, e->extra_udata);
    }
    return -1;
}

static void
exec_extra_file_diff(const char* call_id, const char* path, const char* diff_text, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_file_diff) {
        e->extra->on_file_diff(call_id, path, diff_text, e->extra_udata);
    }
}

static void
exec_extra_plan_update(const char* call_id, const char* plan_json, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_plan_update) {
        e->extra->on_plan_update(call_id, plan_json, e->extra_udata);
    }
}

static int
exec_extra_user_input_request(const char* call_id,
                              const char* questions_json,
                              char*       out_answers_json,
                              size_t      answers_cap,
                              void*       udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_user_input_request) {
        return e->extra->on_user_input_request(
            call_id, questions_json, out_answers_json, answers_cap, e->extra_udata);
    }
    return -1;
}

static bool
exec_extra_steer_poll(char* out_msg, size_t cap, void* udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_steer_poll) {
        return e->extra->on_steer_poll(out_msg, cap, e->extra_udata);
    }
    return false;
}

static void
exec_extra_compact(const char* trigger,
                   const char* strategy,
                   size_t      messages_compacted,
                   size_t      tokens_before,
                   size_t      tokens_after,
                   const char* summary,
                   void*       udata)
{
    exec_extra_ctx_t* e = (exec_extra_ctx_t*)udata;
    if (e->extra && e->extra->on_compact) {
        e->extra->on_compact(trigger,
                             strategy,
                             messages_compacted,
                             tokens_before,
                             tokens_after,
                             summary,
                             e->extra_udata);
    }
}

ai_runtime_result_t
ai_runtime_execute_with_callbacks(csilk_db_pool_t*              pool,
                                  ai_runtime_context_t*         ctx,
                                  const ai_runtime_callbacks_t* extra_cbs,
                                  void*                         extra_udata,
                                  ai_trace_t**                  out_trace)
{
    ai_runtime_result_t   res = {0};
    exec_sync_collector_t coll = {0};
    exec_extra_ctx_t      wrapper = {&coll, extra_cbs, extra_udata};

    ai_runtime_callbacks_t cbs = {
        .on_text_chunk = exec_extra_text,
        .on_thinking_chunk = exec_extra_thinking,
        .on_tool_call = exec_extra_tool_call,
        .on_tool_result = exec_extra_tool_result,
        .on_error = exec_extra_error,
        .on_retry = exec_extra_retry,
        .on_done = exec_extra_done,
        .on_message_persisted = exec_extra_persisted,
        .on_tool_output_chunk = (extra_cbs && extra_cbs->on_tool_output_chunk)
                                    ? exec_extra_tool_output_chunk
                                    : NULL,
        .on_approval_request = (extra_cbs && extra_cbs->on_approval_request)
                                   ? exec_extra_approval_request
                                   : NULL,
        .on_file_diff = (extra_cbs && extra_cbs->on_file_diff) ? exec_extra_file_diff : NULL,
        .on_plan_update = (extra_cbs && extra_cbs->on_plan_update) ? exec_extra_plan_update : NULL,
        .on_user_input_request = (extra_cbs && extra_cbs->on_user_input_request)
                                     ? exec_extra_user_input_request
                                     : NULL,
        .on_steer_poll = (extra_cbs && extra_cbs->on_steer_poll) ? exec_extra_steer_poll : NULL,
        .on_compact = (extra_cbs && extra_cbs->on_compact) ? exec_extra_compact : NULL,
    };

    ai_trace_t* pre_created = NULL;
    if (out_trace && ctx && !ctx->trace) {
        pre_created = ai_trace_create(ctx->user_id, ctx->session_id);
        if (pre_created) {
            ctx->trace = pre_created;
        }
    }

    res.status = ai_runtime_execute_stream(pool, ctx, &cbs, &wrapper);
    res.stats = ctx ? ctx->stats : (ai_runtime_stats_t){0};
    if (res.status.code == AI_RUNTIME_ERR_OK) {
        res.final_content = coll.content;
    } else {
        if (coll.content) {
            free(coll.content);
        }
        res.final_content = NULL;
    }

    if (out_trace) {
        if (pre_created) {
            *out_trace = pre_created;
            ctx->trace = NULL;
        } else if (ctx) {
            *out_trace = ctx->trace;
        }
    }

    return res;
}

ai_runtime_result_t
ai_runtime_execute(csilk_db_pool_t* pool, ai_runtime_context_t* ctx, ai_trace_t** out_trace)
{
    return ai_runtime_execute_with_callbacks(pool, ctx, NULL, NULL, out_trace);
}

/* -------------------------------------------------------------------------- */
/* 兼容旧签名入口                                                               */
/* -------------------------------------------------------------------------- */

char*
ai_runtime_run_loop(csilk_db_pool_t* pool, const ai_loop_options_t* opts, ai_trace_t* trace)
{
    if (!opts || opts->user_id <= 0) {
        return NULL;
    }

    ai_runtime_context_t ctx;
    ai_runtime_context_init(&ctx);
    ctx.user_id = opts->user_id;
    ctx.session_id = opts->session_id;
    if (opts->provider_id) {
        strncpy(ctx.provider_id, opts->provider_id, sizeof(ctx.provider_id) - 1);
    }
    if (opts->model_name) {
        strncpy(ctx.model_name, opts->model_name, sizeof(ctx.model_name) - 1);
    }
    if (opts->max_turns > 0) {
        ctx.limits.max_iterations = opts->max_turns;
    }
    ctx.trace = trace;

    ai_config_t*  cfg = ai_config_acquire();
    csilk_json_t* hist =
        (pool && opts->session_id > 0) ? mf_ai_message_recent(pool, opts->session_id, 20) : NULL;
    if (pool && opts->session_id > 0) {
        ai_summary_flush_pending(pool, opts->session_id);
    }
    char* summary =
        (pool && opts->session_id > 0) ? mf_ai_summary_get(pool, opts->session_id) : NULL;
    csilk_json_free(ctx.messages);
    ctx.messages = ai_memory_build_messages(
        cfg ? cfg->system_prompt : NULL, hist, opts->user_prompt, 20, summary);
    ai_config_release(cfg);
    free(summary);
    if (hist) {
        csilk_json_free(hist);
    }

    ai_runtime_result_t res = ai_runtime_execute(pool, &ctx, NULL);
    ai_runtime_context_free(&ctx);

    return res.final_content;
}

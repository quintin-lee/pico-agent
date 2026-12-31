/**
 * @file loop_retry.c
 * @brief AI Runtime cancellable retry loop, overflow compaction recovery, and global AIMD LLM concurrency gate.
 */
#include "services/ai/runtime/loop_retry_priv.h"
#include "services/ai/runtime/loop_image_budget.h"
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "common/sse_async.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
        long            chunk = remaining > 50L ? 50L : remaining;
        struct timespec backoff = {.tv_sec = 0, .tv_nsec = chunk * 1000000L};
        nanosleep(&backoff, NULL);
        remaining -= chunk;
    }
}

/* -------------------------------------------------------------------------- */
/* Global LLM concurrency gate and adaptive overload cooldown (AIMD)          */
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
        if (loop_retry_priv_is_rate_limit_or_overload_msg(emsg)) {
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
    volatile bool*          cancel_tok = ctx ? ctx->cancel_token : NULL;
    csilk_ai_chat_request_t full_req = *req;
    /* Outbound image-budget projection (JeikCode image_budget port): trim the
     * oldest base64 data-URL images from the OUTBOUND copy when the history
     * exceeds the configured high-water lines. Zero rewrite while under the
     * lines, so prefix caching stays intact. The request points at the live
     * env message array, so this mutates what goes on the wire only when the
     * budget is armed (default: unlimited = no-op). */
    if (ctx && (ctx->limits.max_history_images > 0 || ctx->limits.max_history_image_mb > 0) &&
        msgs_pptr && *msgs_pptr && mc_ptr) {
        (void)loop_project_outbound_images(*msgs_pptr,
                                           *mc_ptr,
                                           ctx->limits.max_history_images,
                                           ctx->limits.max_history_image_mb,
                                           NULL);
    }
    int rc = loop_invoke_chat_gated(env, ai_inst, req, out_res, ext, cancel_tok);
    int                     overflow_attempts = 0;
    int                     oom_shrink_attempts = 0;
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
        /* Client-side OOM (cmodel could not build the request graph, typically
         * deep-copying the full history under memory pressure): a blind retry
         * reproduces the same allocation at the same size and fails again —
         * exactly the 5x "NoMemory" storm users see. Shrink the history first
         * (micro-compact trims bulky tool outputs without an LLM call), then
         * retry so the request graph is smaller than the failed attempt.
         * Counter is per-invocation (like overflow_attempts): concurrent runs
         * must not share it. */
        if (allow_overflow_compact && oom_shrink_attempts < 2 && msgs_pptr && *msgs_pptr && mc_ptr &&
            loop_retry_priv_is_client_oom_error_msg(emsg)) {
            oom_shrink_attempts++;
            size_t old_mc_oom = *mc_ptr;
            size_t bytes_saved_oom = 0;
            size_t pruned_oom = coding_compact_micro_ai_messages(
                *msgs_pptr, old_mc_oom, 2, 16384, &bytes_saved_oom, NULL, NULL);
            if (pruned_oom > 0) {
                ctx->stats.last_prompt_tokens = 0;
                ctx->stats.last_cached_tokens = 0;
                if (cbs && cbs->on_compact) {
                    cbs->on_compact("oom", "micro", pruned_oom, 0, 0, NULL, user_data);
                }
                if (cbs && cbs->on_retry) {
                    cbs->on_retry(attempt + 1,
                                  max_retries,
                                  0,
                                  "client OOM — trimmed history and retrying",
                                  user_data);
                }
                if (bridge && bridge->thinking_accumulated) {
                    bridge->thinking_accumulated[0] = '\0';
                    bridge->thinking_accumulated_len = 0;
                }
                csilk_ai_chat_response_free(out_res);
                memset(out_res, 0, sizeof(*out_res));
                loop_sleep_cancelable_ms(ai_loop_compute_retry_delay_ms(attempt, emsg, -1.0), cancel_tok);
                if (loop_is_cancelled(cancel_tok)) {
                    break;
                }
                if (msgs_pptr && *msgs_pptr && mc_ptr) {
                    full_req.messages = *msgs_pptr;
                    full_req.message_count = *mc_ptr;
                    *req = full_req;
                }
                rc = loop_invoke_chat_gated(env, ai_inst, req, out_res, ext, cancel_tok);
                continue;
            }
        }
        if (allow_overflow_compact && overflow_attempts < 2 && msgs_pptr && *msgs_pptr && mc_ptr &&
            loop_retry_priv_is_context_overflow_error_msg(emsg)) {
            overflow_attempts++;
            size_t old_mc = *mc_ptr;
            size_t tok_before = coding_compact_estimate_ai_messages_tokens(*msgs_pptr, old_mc);
            size_t bytes_saved = 0;
            size_t keep_micro = (overflow_attempts == 1) ? 2 : 0;
            size_t pruned = coding_compact_micro_ai_messages(
                *msgs_pptr, old_mc, keep_micro, 8192, &bytes_saved, NULL, NULL);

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
                size_t extra_pruned = coding_compact_micro_ai_messages(
                    *msgs_pptr, *mc_ptr, 0, 16384, &extra_saved, NULL, NULL);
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
        if (loop_retry_priv_is_non_retryable_runtime_error(emsg)) {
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

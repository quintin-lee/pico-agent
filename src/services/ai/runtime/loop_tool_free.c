/**
 * @file loop_tool_free.c
 * @brief Shared tools-disabled model-call core and visible budget wrap-up helper.
 */
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "domain/ai/rules.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
reset_bridge_accumulators(loop_stream_bridge_t* b)
{
    if (!b) {
        return;
    }
    if (b->accumulated) {
        b->accumulated[0] = '\0';
        b->accumulated_len = 0;
    }
    if (b->thinking_accumulated) {
        b->thinking_accumulated[0] = '\0';
        b->thinking_accumulated_len = 0;
    }
}

static void
record_tool_free_usage(ai_runtime_context_t*          ctx,
                       loop_exec_env_t*               env,
                       csilk_ai_message_t*            msgs,
                       size_t                         mc,
                       const loop_stream_bridge_t*    bridge,
                       const csilk_ai_chat_response_t* res,
                       const ai_cmodel_chat_ext_t*    ext,
                       int                            rc)
{
    int est_prompt = res->prompt_tokens;
    int est_cached = ext->cached_tokens;
    int est_completion = res->completion_tokens;
    int est_reasoning = ext->reasoning_tokens;
    if (rc == 0 && !ext->usage_available && est_prompt == 0 && est_completion == 0) {
        ctx->stats.estimated_fallback_calls++;
        est_prompt = (int)coding_compact_estimate_ai_messages_tokens(msgs, mc);
        if (bridge->accumulated_len > 0 || bridge->thinking_accumulated_len > 0) {
            est_completion =
                (int)((bridge->accumulated_len + bridge->thinking_accumulated_len) / 2 + 1);
        }
    }
    double eff_in = env ? env->eff_price_in : 0.0;
    double eff_cached = env ? env->eff_price_cached_in : eff_in;
    double eff_out = env ? env->eff_price_out : 0.0;
    double cost = 0.0;
    mf_ai_rule_calculate_token_cost_ex(
        est_prompt, est_cached, est_completion, eff_in, eff_cached, eff_out, &cost);
    ai_runtime_limits_record_tokens_ex(
        &ctx->stats, est_prompt, est_cached, est_completion, est_reasoning, cost);
}

static void
init_tool_free_ext(ai_cmodel_chat_ext_t*       ext,
                   const ai_runtime_context_t* ctx,
                   const loop_exec_env_t*      env,
                   bool                        is_hidden)
{
    memset(ext, 0, sizeof(*ext));
    ext->prompt_cache_key = (env && env->prompt_cache_key[0]) ? env->prompt_cache_key : NULL;
    ext->service_tier = ctx->service_tier[0] ? ctx->service_tier : NULL;
    ext->text_verbosity = ctx->model_verbosity[0] ? ctx->model_verbosity : NULL;
    ext->reasoning_summary = ctx->reasoning_summary[0] ? ctx->reasoning_summary : NULL;
    ext->enable_prompt_cache = (!ctx->disable_prompt_cache);
    ext->responses_store =
        (!is_hidden && env && env->is_responses_driver && !ctx->disable_responses_chaining);
}

bool
loop_tool_free_call(loop_exec_env_t*              env,
                    ai_runtime_context_t*         ctx,
                    loop_tool_free_mode_t         mode,
                    const char*                   notice,
                    csilk_ai_message_t**          msgs_pptr,
                    size_t*                       mc_ptr,
                    loop_stream_bridge_t*         bridge,
                    const ai_runtime_callbacks_t* cbs,
                    void*                         user_data,
                    loop_tool_free_out_t*         out)
{
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (!env || !ctx || !msgs_pptr || !mc_ptr || loop_is_cancelled(ctx->cancel_token)) {
        return false;
    }
    bool is_hidden = (mode == LOOP_TOOL_FREE_HIDDEN);
    loop_stream_bridge_t private_bridge = {
        .cbs = NULL,
        .user_data = NULL,
        .cancel_token = ctx->cancel_token,
        .accumulated = NULL,
        .accumulated_len = 0,
        .accumulated_cap = 0,
        .thinking_accumulated = NULL,
        .thinking_accumulated_len = 0,
        .thinking_accumulated_cap = 0,
    };
    loop_stream_bridge_t*         use_bridge = is_hidden ? &private_bridge : bridge;
    const ai_runtime_callbacks_t* use_cbs = is_hidden ? NULL : cbs;
    void*                         use_udata = is_hidden ? NULL : user_data;

    if (!use_bridge) {
        return false;
    }
    if (!is_hidden) {
        reset_bridge_accumulators(use_bridge);
    }
    if (notice && notice[0]) {
        (void)loop_append_user_notice(msgs_pptr, mc_ptr, notice);
    }

    int stream_flag = (!is_hidden && !ctx->disable_stream && use_cbs && use_cbs->on_text_chunk)
                          ? 1
                          : 0;
    csilk_ai_chat_request_t req = {
        .model = env->model,
        .messages = *msgs_pptr,
        .message_count = *mc_ptr,
        .temperature = ctx->temperature,
        .top_p = ctx->top_p,
        .max_tokens = loop_effective_max_tokens(env->is_openai_driver, ctx->max_tokens),
        .stream = stream_flag,
        .on_chunk = loop_stream_on_text_chunk,
        .on_reasoning_chunk = loop_stream_on_thinking_chunk,
        .user_data = use_bridge,
        .tools = NULL,
        .tool_count = 0,
        .tool_choice = NULL,
        .reasoning_effort = ctx->reasoning_effort[0] ? ctx->reasoning_effort : NULL,
        .has_enable_thinking = ctx->has_enable_thinking,
        .enable_thinking = ctx->enable_thinking,
        .timeout_ms = env->http_timeout_ms,
    };

    int max_retries = loop_effective_max_retries(ctx);
    if (max_retries > 2) {
        max_retries = 2;
    }

    ai_cmodel_chat_ext_t     ext;
    csilk_ai_chat_response_t res = {0};
    init_tool_free_ext(&ext, ctx, env, is_hidden);

    int rc = loop_chat_with_retry(env->ai_inst,
                                  &req,
                                  &res,
                                  &ext,
                                  ctx,
                                  env,
                                  use_bridge,
                                  use_cbs,
                                  use_udata,
                                  msgs_pptr,
                                  mc_ptr,
                                  true,
                                  max_retries);
    record_tool_free_usage(ctx, env, *msgs_pptr, *mc_ptr, use_bridge, &res, &ext, rc);

    if (out) {
        out->rc = rc;
        if (rc != 0) {
            snprintf(out->err_msg,
                     sizeof(out->err_msg),
                     "%s",
                     (res.error_message && res.error_message[0]) ? res.error_message
                                                                 : "AI model invocation error");
        }
    }

    /* Hidden checkpoint strictly rejects tool calls even when accompanied by text. */
    if (is_hidden && rc == 0 && res.tool_call_count > 0) {
        if (out) {
            out->got_tool_call = true;
            out->text = NULL;
        }
        csilk_ai_chat_response_free(&res);
        free(private_bridge.accumulated);
        free(private_bridge.thinking_accumulated);
        return false;
    }

    const char* text =
        (res.content && res.content[0]) ? res.content : use_bridge->accumulated;

    /* Thinking models may emit only reasoning without body text; retry once without thinking. */
    if (rc == 0 && (!text || !text[0]) && !loop_is_cancelled(ctx->cancel_token)) {
        csilk_ai_chat_response_free(&res);
        memset(&res, 0, sizeof(res));
        reset_bridge_accumulators(use_bridge);
        req.messages = *msgs_pptr;
        req.message_count = *mc_ptr;
        req.has_enable_thinking = true;
        req.enable_thinking = false;
        req.reasoning_effort = NULL;
        init_tool_free_ext(&ext, ctx, env, is_hidden);
        rc = loop_chat_with_retry(env->ai_inst,
                                  &req,
                                  &res,
                                  &ext,
                                  ctx,
                                  env,
                                  use_bridge,
                                  use_cbs,
                                  use_udata,
                                  msgs_pptr,
                                  mc_ptr,
                                  true,
                                  1);
        record_tool_free_usage(ctx, env, *msgs_pptr, *mc_ptr, use_bridge, &res, &ext, rc);
        if (out) {
            out->rc = rc;
        }
        if (is_hidden && rc == 0 && res.tool_call_count > 0) {
            if (out) {
                out->got_tool_call = true;
                out->text = NULL;
            }
            csilk_ai_chat_response_free(&res);
            free(private_bridge.accumulated);
            free(private_bridge.thinking_accumulated);
            return false;
        }
        text = (res.content && res.content[0]) ? res.content : use_bridge->accumulated;
    }

    bool ok = false;
    if (rc == 0 && text && text[0] && (!is_hidden || res.tool_call_count == 0)) {
        if (out) {
            out->text = strdup(text);
            ok = (out->text != NULL);
        } else {
            ok = true;
        }
    } else if (out && res.tool_call_count > 0) {
        out->got_tool_call = true;
    }

    csilk_ai_chat_response_free(&res);
    if (is_hidden) {
        free(private_bridge.accumulated);
        free(private_bridge.thinking_accumulated);
    }
    return ok;
}

bool
loop_execute_budget_wrap(csilk_db_pool_t*              pool,
                         ai_runtime_context_t*         ctx,
                         loop_exec_env_t*              env,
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
    if (!msgs_pptr || !mc_ptr || loop_is_cancelled(ctx->cancel_token)) {
        return false;
    }
    char wrap_notice[768];
    snprintf(wrap_notice,
             sizeof(wrap_notice),
             "[Runtime notice] Execution limit reached (%s). Tools disabled — do NOT call tools. Summarize: "
             "(1) completed, (2) remaining, (3) next steps.",
             (limit_reason && limit_reason[0]) ? limit_reason : "execution budget reached");

    loop_exec_env_t local_env;
    loop_exec_env_t* use_env = env;
    if (!use_env) {
        memset(&local_env, 0, sizeof(local_env));
        local_env.ai_inst = ai_inst;
        local_env.model = model;
        local_env.is_openai_driver = is_openai_driver;
        local_env.http_timeout_ms = http_timeout_ms;
        local_env.eff_price_in = eff_price_in;
        local_env.eff_price_cached_in = eff_price_in;
        local_env.eff_price_out = eff_price_out;
        use_env = &local_env;
    }

    int stream_flag = (!ctx->disable_stream && cbs && cbs->on_text_chunk) ? 1 : 0;
    loop_tool_free_out_t out = {0};
    bool ok = loop_tool_free_call(use_env,
                                  ctx,
                                  LOOP_TOOL_FREE_VISIBLE,
                                  wrap_notice,
                                  msgs_pptr,
                                  mc_ptr,
                                  bridge,
                                  cbs,
                                  user_data,
                                  &out);
    if (ok && out.text && out.text[0]) {
        if (!stream_flag && cbs && cbs->on_text_chunk) {
            cbs->on_text_chunk(out.text, user_data);
        }
        snprintf(ctx->stats.finish_reason, sizeof(ctx->stats.finish_reason), "budget");
        ai_runtime_status_set(status, AI_RUNTIME_ERR_OK, "OK", NULL);
        const char* mem_refs_s =
            ctx->metadata ? csilk_json_get_string(ctx->metadata, "_memory_refs_json") : NULL;
        loop_persist_assistant_message(
            pool,
            ctx->session_id,
            model,
            out.text,
            (bridge->thinking_accumulated && bridge->thinking_accumulated[0])
                ? bridge->thinking_accumulated
                : NULL,
            tc_record,
            mem_refs_s,
            cbs,
            user_data);
        free(out.text);
        return true;
    }
    free(out.text);
    return false;
}

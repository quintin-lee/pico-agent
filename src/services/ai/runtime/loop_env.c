/**
 * @file loop_env.c
 * @brief AI Runtime loop environment setup/cleanup, streaming bridge callbacks, skill L1 prompt construction,
 *        message persistence, trace settlement, terminal notification.
 */
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/runtime/session.h"
#include "services/ai/memory/memory.h"
#include "services/ai/memory/summary.h"
#include "services/ai/model/provider.h"
#include "services/ai/policy/policy.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/tool_router.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/context/coding_task_ledger.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/trace/otel.h"
#include "services/ai/ai_tools.h"
#include "common/http_safety.h"
#include "domain/ai/rules.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "infrastructure/repositories/skill_repo_impl.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>


void
loop_stream_on_text_chunk(const char* chunk, void* user_data)
{
    if (!chunk || !user_data) {
        return;
    }
    loop_stream_bridge_t* b = (loop_stream_bridge_t*)user_data;
    /* Client already disconnected: stop accumulating and forwarding, ensuring persisted text == text actually seen by the user */
    if (b->cancel_token && *(b->cancel_token)) {
        return;
    }
    size_t clen = strlen(chunk);
    if (b->accumulated_len + clen + 1 > b->accumulated_cap) {
        size_t need = b->accumulated_len + clen + 1;
        size_t new_cap =
            (b->accumulated_cap == 0) ? (need > 1024 ? need : 1024) : (b->accumulated_cap * 2 + clen);
        char*  new_buf = (char*)realloc(b->accumulated, new_cap);
        if (new_buf) {
            if (b->accumulated_cap == 0) {
                new_buf[0] = '\0';
            }
            b->accumulated = new_buf;
            b->accumulated_cap = new_cap;
        }
    }
    if (b->accumulated && b->accumulated_len + clen + 1 <= b->accumulated_cap) {
        memcpy(b->accumulated + b->accumulated_len, chunk, clen);
        b->accumulated_len += clen;
        b->accumulated[b->accumulated_len] = '\0';
    }
    if (b->cbs && b->cbs->on_text_chunk) {
        b->cbs->on_text_chunk(chunk, b->user_data);
    }
}

void
loop_stream_on_thinking_chunk(const char* chunk, void* user_data)
{
    if (!chunk || !user_data) {
        return;
    }
    loop_stream_bridge_t* b = (loop_stream_bridge_t*)user_data;
    if (b->cancel_token && *(b->cancel_token)) {
        return;
    }
    size_t clen = strlen(chunk);
    if (b->thinking_accumulated_len + clen + 1 > b->thinking_accumulated_cap) {
        size_t need = b->thinking_accumulated_len + clen + 1;
        size_t new_cap = (b->thinking_accumulated_cap == 0)
                             ? (need > 1024 ? need : 1024)
                             : (b->thinking_accumulated_cap * 2 + clen);
        char* new_buf = (char*)realloc(b->thinking_accumulated, new_cap);
        if (new_buf) {
            if (b->thinking_accumulated_cap == 0) {
                new_buf[0] = '\0';
            }
            b->thinking_accumulated = new_buf;
            b->thinking_accumulated_cap = new_cap;
        }
    }
    if (b->thinking_accumulated &&
        b->thinking_accumulated_len + clen + 1 <= b->thinking_accumulated_cap) {
        memcpy(b->thinking_accumulated + b->thinking_accumulated_len, chunk, clen);
        b->thinking_accumulated_len += clen;
        b->thinking_accumulated[b->thinking_accumulated_len] = '\0';
    }
    if (b->cbs && b->cbs->on_thinking_chunk) {
        b->cbs->on_thinking_chunk(chunk, b->user_data);
    }
}

/* -------------------------------------------------------------------------- */
/* HTTP timeout                                                                    */
/* -------------------------------------------------------------------------- */

static int
loop_ai_http_timeout_ms(void)
{
    const char* env = getenv("PICO_AGENT_AI_HTTP_TIMEOUT_MS");
    if (env && env[0]) {
        long v = atol(env);
        if (v > 0) {
            return (int)v;
        }
        if (v == 0) {
            return 0;
        }
    }
    return LOOP_AI_HTTP_TIMEOUT_MS;
}

/* -------------------------------------------------------------------------- */
/* Skill L1 prompt construction                                                           */
/* -------------------------------------------------------------------------- */


ai_runtime_status_t
loop_prepare_env(ai_runtime_context_t*         ctx,
                 const ai_runtime_callbacks_t* cbs,
                 void*                         user_data,
                 loop_exec_env_t*              env)
{
    ai_runtime_status_t status = {0};
    memset(env, 0, sizeof(*env));

    if (!ctx) {
        ai_runtime_status_set(
            &status, AI_RUNTIME_ERR_VALIDATION, "Context is NULL", "ctx cannot be NULL");
        if (cbs && cbs->on_error) {
            cbs->on_error(&status, user_data);
        }
        return status;
    }

    if (ctx->cancel_token && *(ctx->cancel_token)) {
        ai_runtime_status_set(&status,
                              AI_RUNTIME_ERR_CANCELLED,
                              "Execution cancelled by client",
                              "Cancellation token signaled");
        if (cbs && cbs->on_error) {
            cbs->on_error(&status, user_data);
        }
        return status;
    }

    if (ctx->user_id <= 0) {
        ai_runtime_status_set(
            &status, AI_RUNTIME_ERR_VALIDATION, "Invalid user context", "user_id must be > 0");
        if (cbs && cbs->on_error) {
            cbs->on_error(&status, user_data);
        }
        return status;
    }

    /* 2. Match LLM provider and model config (acquire snapshot reference, held for the entire function) */
    env->cfg = ai_config_acquire();
    if (ctx->provider_id[0]) {
        env->prov = ai_config_find_provider(env->cfg, ctx->provider_id);
    }
    if (!env->prov && env->cfg) {
        env->prov = ai_config_default_provider(env->cfg);
    }

    char resolved_key[512] = {0};
    bool has_resolved_key =
        (env->prov &&
         ai_provider_resolve_api_key(env->prov, resolved_key, sizeof(resolved_key)) == 0);
    const char* dname = env->prov ? ai_provider_resolve_driver(env->prov) : "";
    bool        is_ollama = (strcmp(dname, "ollama") == 0);
    env->is_openai_driver = (strcmp(dname, "openai") == 0);
    env->is_responses_driver = (strcmp(dname, "openai_responses") == 0);
    if (ctx->prompt_cache_key[0]) {
        snprintf(env->prompt_cache_key, sizeof(env->prompt_cache_key), "%s", ctx->prompt_cache_key);
    } else if (!ctx->disable_prompt_cache) {
        uint64_t    h = 1469598103934665603ULL;
        const char* parts[3] = {
            ctx->compact_session_id[0] ? ctx->compact_session_id : "nosess",
            ctx->workspace_root[0] ? ctx->workspace_root : "nows",
            env->prov ? env->prov->id : "noprov",
        };
        for (int pi = 0; pi < 3; pi++) {
            for (const unsigned char* s = (const unsigned char*)parts[pi]; *s; s++) {
                h ^= (uint64_t)(*s);
                h *= 1099511628211ULL;
            }
            h ^= 0xffULL;
            h *= 1099511628211ULL;
        }
        snprintf(env->prompt_cache_key, sizeof(env->prompt_cache_key), "pico-v1-%016llx", (unsigned long long)h);
    }
    if (!env->prov || (!has_resolved_key && !is_ollama)) {
        explicit_bzero(resolved_key, sizeof(resolved_key));
        ai_runtime_status_set(&status,
                              AI_RUNTIME_ERR_MODEL,
                              "No available AI provider",
                              "Provider not configured or missing API key");
        if (cbs && cbs->on_error) {
            cbs->on_error(&status, user_data);
        }
        ai_config_release(env->cfg);
        env->cfg = NULL;
        return status;
    }

    env->model = ctx->model_name[0] ? ctx->model_name
                                    : ((env->cfg && env->cfg->default_model[0])
                                           ? env->cfg->default_model
                                           : ((env->prov->models && env->prov->model_count > 0 &&
                                               env->prov->models[0] && env->prov->models[0][0])
                                                  ? env->prov->models[0]
                                                  : "default"));

    /* 2.5 Resolve effective price */
    mf_ai_rule_model_prices(env->prov->id,
                            env->model,
                            env->prov->price_input > 0.0 ? &env->prov->price_input : NULL,
                            env->prov->price_output > 0.0 ? &env->prov->price_output : NULL,
                            &env->eff_price_in,
                            &env->eff_price_out);
    env->eff_price_cached_in =
        env->eff_price_in * mf_ai_rule_cached_input_multiplier(env->model, dname);

    /* 3. Construct the AI driver instance */
    if (env->prov->base_url[0]) {
        bool allow_local = ai_provider_allow_local(dname);
        bool has_proxy = mf_http_env_has_proxy();
        if (mf_http_validate_and_resolve_url(
                env->prov->base_url, 512, allow_local, has_proxy, NULL, 0) != 0) {
            explicit_bzero(resolved_key, sizeof(resolved_key));
            const char* detail =
                allow_local
                    ? "AI provider base_url failed SSRF validation (invalid URL, blocked link-local/metadata IP, or DNS failure)"
                    : "AI provider base_url failed SSRF validation (set PICO_AGENT_AI_ALLOW_LOCAL=1 to allow private/local endpoints)";
            ai_runtime_status_set(&status,
                                  AI_RUNTIME_ERR_POLICY,
                                  "Blocked AI base_url",
                                  detail);
            if (cbs && cbs->on_error) {
                cbs->on_error(&status, user_data);
            }
            ai_config_release(env->cfg);
            env->cfg = NULL;
            return status;
        }
    }
    const char* key = has_resolved_key ? resolved_key : "dummy";
    env->ai_inst = csilk_ai_new(dname, key, env->prov->base_url[0] ? env->prov->base_url : NULL);
    if (ai_cmodel_driver_supported(dname)) {
        env->cmodel_client = ai_cmodel_client_create(
            dname, key, env->prov->base_url[0] ? env->prov->base_url : NULL);
    }
    explicit_bzero(resolved_key, sizeof(resolved_key));
    if (!env->ai_inst) {
        ai_runtime_status_set(&status,
                              AI_RUNTIME_ERR_MODEL,
                              "Failed to create AI driver instance",
                              "csilk_ai_new returned NULL");
        if (cbs && cbs->on_error) {
            cbs->on_error(&status, user_data);
        }
        ai_config_release(env->cfg);
        env->cfg = NULL;
        return status;
    }

    loop_env_resolve_tools(ctx, env);

    if (loop_env_build_messages(ctx, env) != 0) {
        loop_cleanup_env(env);
        ai_runtime_status_set(&status,
                              AI_RUNTIME_ERR_MODEL,
                              "Out of memory allocating messages",
                              "Out of memory allocating messages");
        if (cbs && cbs->on_error) {
            cbs->on_error(&status, user_data);
        }
        return status;
    }

    if (ctx->compact_session_id[0]) {
        char    boot_id[CODING_TASK_LEDGER_BOOT_ID_CAP] = {0};
        struct timespec now_ts;
        clock_gettime(CLOCK_REALTIME, &now_ts);
        int64_t now_ms = (int64_t)now_ts.tv_sec * 1000LL + now_ts.tv_nsec / 1000000LL;
        coding_task_ledger_boot_id(boot_id, sizeof(boot_id));
        char* notice = coding_task_ledger_reconcile_and_format(
            ctx->compact_session_id, boot_id, now_ms);
        if (notice && notice[0]) {
            (void)loop_append_user_notice(&env->msgs, &env->mc, notice);
        }
        free(notice);
    }

    /* 6. Initialize trace */
    env->trace = ctx->trace;
    if (!env->trace) {
        env->trace = ai_trace_create(ctx->user_id, ctx->session_id);
        if (env->trace) {
            env->auto_created_trace = 1;
        }
    }
    if (env->trace) {
        if (!env->trace->provider[0] || !env->trace->model[0]) {
            ai_trace_set_provider(env->trace, env->prov->id, env->model);
        }
        if (env->trace->max_tokens == 0 && env->trace->temperature == 0.0 &&
            env->trace->top_p == 0.0) {
            ai_trace_set_params(env->trace, ctx->temperature, ctx->max_tokens, ctx->top_p);
        }
    }

    int base_timeout = loop_ai_http_timeout_ms();
    if (ctx->limits.timeout_ms > 0) {
        int limit_ms = (ctx->limits.timeout_ms > INT_MAX) ? INT_MAX : (int)ctx->limits.timeout_ms;
        if (base_timeout <= 0 || limit_ms < base_timeout) {
            base_timeout = limit_ms;
        }
    }
    env->http_timeout_ms = base_timeout;

    return status;
}

void
loop_cleanup_env(loop_exec_env_t* env)
{
    if (!env) {
        return;
    }
    if (env->cmodel_client) {
        ai_cmodel_client_destroy(env->cmodel_client);
        env->cmodel_client = NULL;
    }
    if (env->ai_inst) {
        csilk_ai_free(env->ai_inst);
        env->ai_inst = NULL;
    }
    if (env->routed_tools) {
        free(env->routed_tools);
        env->routed_tools = NULL;
    }
    if (env->coding_merged_tools) {
        free(env->coding_merged_tools);
        env->coding_merged_tools = NULL;
    }
    if (env->local_mcp_tools) {
        coding_local_mcp_free_tools(env->local_mcp_tools, env->local_mcp_tool_count);
        env->local_mcp_tools = NULL;
        env->local_mcp_tool_count = 0;
    }
    if (env->mcp_merged && env->merged_tools) {
        mcp_bridge_free_merged(env->merged_tools, env->merged_tool_count);
        env->merged_tools = NULL;
        env->merged_tool_count = 0;
        env->tools = NULL;
    }
    if (env->msgs) {
        for (size_t i = 0; i < env->mc; i++) {
            if (env->msgs[i].content) {
                free((void*)env->msgs[i].content);
            }
            if (env->msgs[i].tool_call_id) {
                free((void*)env->msgs[i].tool_call_id);
            }
            if (env->msgs[i].tool_calls) {
                for (size_t j = 0; j < env->msgs[i].tool_call_count; j++) {
                    free(env->msgs[i].tool_calls[j].id);
                    free(env->msgs[i].tool_calls[j].name);
                    free(env->msgs[i].tool_calls[j].arguments);
                }
                free(env->msgs[i].tool_calls);
            }
        }
        free(env->msgs);
        env->msgs = NULL;
    }
    if (env->owner_sys_prompt) {
        free(env->owner_sys_prompt);
        env->owner_sys_prompt = NULL;
    }
    if (env->cfg) {
        ai_config_release(env->cfg);
        env->cfg = NULL;
    }
}

/* -------------------------------------------------------------------------- */
/* Message persistence                                                                   */
/* -------------------------------------------------------------------------- */

void
loop_persist_assistant_message(csilk_db_pool_t*              pool,
                               int64_t                       session_id,
                               const char*                   model,
                               const char*                   content,
                               const char*                   thinking,
                               csilk_json_t*                 tc_record,
                               const char*                   memory_refs_json,
                               const ai_runtime_callbacks_t* cbs,
                               void*                         user_data)
{
    if (!pool || session_id <= 0) {
        return;
    }
    if ((!content || !content[0]) && (!thinking || !thinking[0])) {
        return;
    }
    char*       sanitized = (content && content[0]) ? ai_strip_markdown_images(content) : NULL;
    const char* final_content = sanitized ? sanitized : (content ? content : "");
    size_t      tcj_len = 0;
    char*       tcj_str =
        csilk_json_array_size(tc_record) > 0 ? csilk_json_serialize(tc_record, &tcj_len) : NULL;
    int64_t persisted_id = mf_ai_message_insert_ex(
        pool, session_id, "assistant", final_content, model, thinking, tcj_str, memory_refs_json);
    if (persisted_id > 0 && cbs && cbs->on_message_persisted) {
        cbs->on_message_persisted("assistant", persisted_id, user_data);
    }
    free(sanitized);
    free(tcj_str);
}

/* -------------------------------------------------------------------------- */
/* Trace settlement                                                                   */
/* -------------------------------------------------------------------------- */

void
loop_finalize_trace(ai_trace_t*               trace,
                    int                       auto_created_trace,
                    csilk_db_pool_t*          pool,
                    double                    eff_price_in,
                    double                    eff_price_out,
                    int64_t                   prompt_tokens,
                    int64_t                   completion_tokens,
                    const ai_runtime_stats_t* stats,
                    ai_runtime_status_t*      status)
{
    if (!trace) {
        return;
    }
    ai_trace_set_price(trace, eff_price_in, eff_price_out);
    ai_trace_calculate_tokens_and_cost(trace, prompt_tokens, completion_tokens);
    if (stats) {
        trace->cached_tokens = stats->cached_tokens;
        trace->reasoning_tokens = stats->reasoning_tokens;
        if (stats->finish_reason[0]) {
            snprintf(trace->finish_reason, sizeof(trace->finish_reason), "%s", stats->finish_reason);
        }
        if (stats->total_cost > 0.0) {
            trace->cost_usd = stats->total_cost;
        }
    }
    if (status && status->code != AI_RUNTIME_ERR_OK) {
        char err_full[768];
        if (status->detail[0] && strcmp(status->detail, status->message) != 0) {
            snprintf(err_full, sizeof(err_full), "%s: %s", status->message, status->detail);
        } else {
            snprintf(err_full, sizeof(err_full), "%s", status->message);
        }
        ai_trace_finish(trace, "error", err_full);
    } else {
        ai_trace_finish(trace, "ok", NULL);
    }
    if (pool) {
        mf_ai_trace_save(pool, trace);
    }
    ai_otel_export_trace(trace);
    if (auto_created_trace == 1) {
        ai_trace_destroy(trace);
    }
}

/* -------------------------------------------------------------------------- */
/* Terminal notification                                                                     */
/* -------------------------------------------------------------------------- */

void
loop_notify_final_status(const ai_runtime_status_t*    status,
                         const ai_runtime_stats_t*     stats,
                         const ai_runtime_callbacks_t* cbs,
                         void*                         user_data)
{
    if (status->code == AI_RUNTIME_ERR_OK) {
        if (cbs && cbs->on_done) {
            cbs->on_done(stats, user_data);
        }
    } else {
        if (cbs && cbs->on_error) {
            cbs->on_error(status, user_data);
        }
    }
}

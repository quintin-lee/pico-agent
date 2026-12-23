/**
 * @file loop_env.c
 * @brief AI Runtime loop 环境准备/清理、流式桥接回调、技能 L1 prompt 构建、
 *        消息持久化、trace 结算、终态通知。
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
#include "services/ai/coding/coding_compact.h"
#include "services/ai/coding/coding_context.h"
#include "services/ai/coding/coding_local_mcp.h"
#include "services/ai/coding/coding_skills.h"
#include "services/ai/coding/coding_subagent.h"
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

static bool
csv_contains_tool_name(const char* csv, const char* name)
{
    if (!csv || !csv[0] || !name || !name[0]) {
        return false;
    }
    const char* p = csv;
    size_t      nlen = strlen(name);
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char* start = p;
        while (*p && *p != ',') {
            p++;
        }
        const char* end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) {
            end--;
        }
        if ((size_t)(end - start) == nlen && strncmp(start, name, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static bool
is_subagent_mgmt_tool(const char* name)
{
    if (!name) {
        return false;
    }
    return strcmp(name, "delegate_task") == 0 || strcmp(name, "spawn_agent") == 0 ||
           strcmp(name, "send_to_agent") == 0 || strcmp(name, "wait_agent") == 0 ||
           strcmp(name, "list_agents") == 0 || strcmp(name, "close_agent") == 0;
}

static bool
loop_has_subagent_tools(const loop_exec_env_t* env)
{
    if (!env || !env->tools || env->tool_count == 0) {
        return false;
    }
    for (size_t i = 0; i < env->tool_count; i++) {
        const char* nm = env->tools[i].function.name;
        if (nm && (strcmp(nm, "delegate_task") == 0 || strcmp(nm, "spawn_agent") == 0)) {
            return true;
        }
    }
    return false;
}

static void
loop_filter_coding_tools(const ai_runtime_context_t* ctx, loop_exec_env_t* env)
{
    if (!ctx || !env || !ctx->enable_coding_tools || !env->tools || env->tool_count == 0) {
        return;
    }
    int cur_max_conc = 0, cur_max_depth = CODING_SUBAGENT_DEFAULT_MAX_DEPTH, cur_turns = 0;
    coding_subagent_get_limits(&cur_max_conc, &cur_max_depth, &cur_turns);
    int eff_max_depth = (ctx->subagent_max_depth > 0) ? ctx->subagent_max_depth : cur_max_depth;
    if (eff_max_depth < 1) {
        eff_max_depth = 1;
    }

    bool need_filter = (ctx->subagent_depth > 0) || (ctx->allowed_tools[0] != '\0') ||
                       (ctx->disallowed_tools[0] != '\0');
    if (!need_filter) {
        return;
    }

    csilk_ai_tool_t* filtered =
        (csilk_ai_tool_t*)calloc(env->tool_count, sizeof(csilk_ai_tool_t));
    if (!filtered) {
        return;
    }
    size_t kept = 0;
    for (size_t i = 0; i < env->tool_count; i++) {
        const char* nm = env->tools[i].function.name;
        if (!nm || !nm[0]) {
            continue;
        }
        if (ctx->subagent_depth > 0 && strcmp(nm, "request_user_input") == 0) {
            continue;
        }
        if (ctx->subagent_depth >= eff_max_depth && is_subagent_mgmt_tool(nm)) {
            continue;
        }
        if (ctx->subagent_depth > 0 && ctx->sandbox_mode == AI_SANDBOX_READ_ONLY &&
            strcmp(nm, "apply_patch") == 0) {
            continue;
        }
        if (ctx->allowed_tools[0] != '\0' && !csv_contains_tool_name(ctx->allowed_tools, nm)) {
            continue;
        }
        if (ctx->disallowed_tools[0] != '\0' && csv_contains_tool_name(ctx->disallowed_tools, nm)) {
            continue;
        }
        filtered[kept++] = env->tools[i];
    }
    if (env->coding_merged_tools && env->coding_merged_tools != filtered) {
        free(env->coding_merged_tools);
    }
    env->coding_merged_tools = filtered;
    env->tools = filtered;
    env->tool_count = kept;
}

/* -------------------------------------------------------------------------- */
/* 流式桥接回调                                                                 */
/* -------------------------------------------------------------------------- */

void
loop_stream_on_text_chunk(const char* chunk, void* user_data)
{
    if (!chunk || !user_data) {
        return;
    }
    loop_stream_bridge_t* b = (loop_stream_bridge_t*)user_data;
    /* 客户端已断开：停止累积与转发，保证落库文本 == 用户实际看到的文本 */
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
/* HTTP 超时                                                                    */
/* -------------------------------------------------------------------------- */

static int
loop_ai_http_timeout_ms(void)
{
    const char* env = getenv("MINEFOLIO_AI_HTTP_TIMEOUT_MS");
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
/* 技能 L1 prompt 构建                                                           */
/* -------------------------------------------------------------------------- */

static char*
loop_build_skills_l1_prompt(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return NULL;
    }
    csilk_json_t* list = skill_repo_list(pool, user_id, NULL, 1);
    if (!list) {
        return NULL;
    }
    size_t count = csilk_json_array_size(list);
    if (count == 0) {
        csilk_json_free(list);
        return NULL;
    }

    const char* header =
        "\n\n[AVAILABLE AGENT SKILLS (L1 Metadata)]\n"
        "When the user's request matches any specialized skill below, call `use_skill` with "
        "`skill_name` to load its L2 domain instructions or run its L3 script before answering:\n";

    size_t total_cap = strlen(header) + 64;
    for (size_t i = 0; i < count; i++) {
        csilk_json_t* item = csilk_json_array_get(list, i);
        const char*   name = csilk_json_get_string(item, "name");
        const char*   cat = csilk_json_get_string(item, "category");
        const char*   desc = csilk_json_get_string(item, "description");
        if (name && name[0]) {
            total_cap += strlen(name) + (cat ? strlen(cat) : 0) + (desc ? strlen(desc) : 0) + 16;
        }
    }

    char* buf = (char*)malloc(total_cap);
    if (!buf) {
        csilk_json_free(list);
        return NULL;
    }

    size_t pos = (size_t)snprintf(buf, total_cap, "%s", header);
    for (size_t i = 0; i < count && pos + 1 < total_cap; i++) {
        csilk_json_t* item = csilk_json_array_get(list, i);
        const char*   name = csilk_json_get_string(item, "name");
        const char*   cat = csilk_json_get_string(item, "category");
        const char*   desc = csilk_json_get_string(item, "description");
        if (!name || !name[0]) {
            continue;
        }
        int written = snprintf(buf + pos,
                               total_cap - pos,
                               "- %s [%s]: %s\n",
                               name,
                               (cat && cat[0]) ? cat : "finance",
                               desc ? desc : "");
        if (written > 0) {
            pos += (size_t)written;
        }
    }

    csilk_json_free(list);
    return buf;
}

static const char*
loop_norm_role(const char* r)
{
    if (!r) {
        return "user";
    }
    if (strcmp(r, "system") == 0) {
        return "system";
    }
    if (strcmp(r, "assistant") == 0) {
        return "assistant";
    }
    if (strcmp(r, "tool") == 0) {
        return "tool";
    }
    return "user";
}

static void
loop_copy_json_tool_calls(const csilk_json_t* item, csilk_ai_message_t* dst)
{
    if (!item || !dst) {
        return;
    }
    const csilk_json_t* tc_arr = csilk_json_get_array(item, "tool_calls");
    if (!tc_arr || !csilk_json_is_array(tc_arr)) {
        return;
    }
    size_t n = csilk_json_array_size(tc_arr);
    if (n == 0) {
        return;
    }
    csilk_ai_tool_call_t* calls = (csilk_ai_tool_call_t*)calloc(n, sizeof(csilk_ai_tool_call_t));
    if (!calls) {
        return;
    }
    size_t out_n = 0;
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* tc = csilk_json_array_get(tc_arr, i);
        if (!tc || !csilk_json_is_object(tc)) {
            continue;
        }
        const csilk_json_t* fn = csilk_json_get_object(tc, "function");
        const char*         id = csilk_json_get_string(tc, "id");
        const char*         name = csilk_json_get_string(tc, "name");
        const char*         args = csilk_json_get_string(tc, "arguments");
        if (fn) {
            if (!name || !name[0]) {
                name = csilk_json_get_string(fn, "name");
            }
            if (!args || !args[0]) {
                args = csilk_json_get_string(fn, "arguments");
            }
        }
        if (!name || !name[0]) {
            continue;
        }
        calls[out_n].id = strdup((id && id[0]) ? id : "");
        calls[out_n].name = strdup(name);
        calls[out_n].arguments = strdup((args && args[0]) ? args : "{}");
        if (!calls[out_n].id || !calls[out_n].name || !calls[out_n].arguments) {
            free(calls[out_n].id);
            free(calls[out_n].name);
            free(calls[out_n].arguments);
            break;
        }
        out_n++;
    }
    if (out_n > 0) {
        dst->tool_calls = calls;
        dst->tool_call_count = out_n;
    } else {
        free(calls);
    }
}

/* -------------------------------------------------------------------------- */
/* 环境准备 / 清理                                                              */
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

    /* 2. 匹配大模型服务商与模型配置（acquire 快照引用，整个函数期间持有） */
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

    /* 2.5 解析生效价格 */
    mf_ai_rule_model_prices(env->prov->id,
                            env->model,
                            env->prov->price_input > 0.0 ? &env->prov->price_input : NULL,
                            env->prov->price_output > 0.0 ? &env->prov->price_output : NULL,
                            &env->eff_price_in,
                            &env->eff_price_out);

    /* 3. 构造 AI 驱动实例 */
    if (env->prov->base_url[0]) {
        bool allow_local = ai_provider_allow_local(dname);
        if (mf_http_validate_and_resolve_url(
                env->prov->base_url, 512, allow_local, false, NULL, 0) != 0) {
            explicit_bzero(resolved_key, sizeof(resolved_key));
            ai_runtime_status_set(&status,
                                  AI_RUNTIME_ERR_POLICY,
                                  "Blocked AI base_url",
                                  "AI provider base_url failed SSRF validation");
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

    /* 4. 解析可用工具集（除非显式禁用工具，否则全量合并 MCP 工具后按意图动态筛选子集） */
    env->tool_count = ctx->disable_tools ? 0 : ctx->tool_count;
    env->tools = ctx->disable_tools ? NULL : ctx->tools;
    if (!ctx->disable_tools && !env->tools && env->tool_count == 0) {
        if (ctx->enable_coding_tools) {
            /* Coding Agent 模式：注入全部内置 Coding 工具（可选保留用户 MCP/通用工具），跳过财务意图裁剪 */
            csilk_db_pool_t* mcp_pool = db_get_pool();
            if (mcp_pool) {
                env->merged_tools =
                    mcp_bridge_merge_tools(mcp_pool, ctx->user_id, &env->merged_tool_count);
                env->mcp_merged = (env->merged_tools != NULL);
                size_t coding_merged_count = 0;
                env->coding_merged_tools = ai_tool_merge_with_coding_definitions(
                    env->merged_tools, env->merged_tool_count, &coding_merged_count);
                if (env->coding_merged_tools && coding_merged_count > 0) {
                    env->tools = env->coding_merged_tools;
                    env->tool_count = coding_merged_count;
                } else {
                    env->tools = ai_tool_get_coding_csilk_definitions(&env->tool_count);
                }
            } else {
                size_t                 base_cnt = 0;
                const csilk_ai_tool_t* coding_defs = ai_tool_get_coding_csilk_definitions(&base_cnt);
                if (ctx->workspace_root[0]) {
                    env->local_mcp_tools = coding_local_mcp_build_tools(
                        ctx->workspace_root, &env->local_mcp_tool_count);
                }
                coding_skill_meta_t tmp_sk;
                bool                has_local_skills =
                    ctx->workspace_root[0] &&
                    coding_skills_discover(ctx->workspace_root, &tmp_sk, 1) > 0;
                const ai_tool_t* sk_use = has_local_skills ? ai_tool_find("use_skill") : NULL;
                const ai_tool_t* sk_list = has_local_skills ? ai_tool_find("list_skills") : NULL;
                const ai_tool_t* ws_search = ctx->enable_web_search ? ai_tool_find("web_search") : NULL;
                const ai_tool_t* ws_fetch = ctx->enable_web_search ? ai_tool_find("fetch_webpage") : NULL;
                size_t           extra_sk = (sk_use ? 1 : 0) + (sk_list ? 1 : 0) +
                                            (ws_search ? 1 : 0) + (ws_fetch ? 1 : 0);
                size_t           tot = base_cnt + env->local_mcp_tool_count + extra_sk;
                if (env->local_mcp_tool_count > 0 || extra_sk > 0) {
                    csilk_ai_tool_t* combined =
                        (csilk_ai_tool_t*)calloc(tot, sizeof(csilk_ai_tool_t));
                    if (combined) {
                        size_t pos = 0;
                        for (size_t i = 0; i < base_cnt; i++) {
                            combined[pos++] = coding_defs[i];
                        }
                        if (sk_use) {
                            combined[pos++] = (csilk_ai_tool_t){
                                .type = "function",
                                .function = {.name = sk_use->name,
                                             .description = sk_use->description,
                                             .parameters_json = sk_use->parameters_schema},
                            };
                        }
                        if (sk_list) {
                            combined[pos++] = (csilk_ai_tool_t){
                                .type = "function",
                                .function = {.name = sk_list->name,
                                             .description = sk_list->description,
                                             .parameters_json = sk_list->parameters_schema},
                            };
                        }
                        if (ws_search) {
                            combined[pos++] = (csilk_ai_tool_t){
                                .type = "function",
                                .function = {.name = ws_search->name,
                                             .description = ws_search->description,
                                             .parameters_json = ws_search->parameters_schema},
                            };
                        }
                        if (ws_fetch) {
                            combined[pos++] = (csilk_ai_tool_t){
                                .type = "function",
                                .function = {.name = ws_fetch->name,
                                             .description = ws_fetch->description,
                                             .parameters_json = ws_fetch->parameters_schema},
                            };
                        }
                        for (size_t i = 0; i < env->local_mcp_tool_count; i++) {
                            combined[pos++] = env->local_mcp_tools[i];
                        }
                        env->coding_merged_tools = combined;
                        env->tools = combined;
                        env->tool_count = pos;
                    } else {
                        env->tools = coding_defs;
                        env->tool_count = base_cnt;
                    }
                } else {
                    env->tools = coding_defs;
                    env->tool_count = base_cnt;
                }
            }
        } else {
            env->merged_tools =
                mcp_bridge_merge_tools(db_get_pool(), ctx->user_id, &env->merged_tool_count);
            env->mcp_merged = (env->merged_tools != NULL);

            const char* last_user_msg = NULL;
            const char* rt_ctx_msg = NULL;
            if (ctx->messages && csilk_json_is_array(ctx->messages)) {
                size_t mcnt = csilk_json_array_size(ctx->messages);
                for (size_t i = 0; i < mcnt; i++) {
                    csilk_json_t* item = csilk_json_array_get(ctx->messages, i);
                    const char*   role = item ? csilk_json_get_string(item, "role") : NULL;
                    const char*   content = item ? csilk_json_get_string(item, "content") : NULL;
                    if (!role || !content) {
                        continue;
                    }
                    if (strcmp(role, "user") == 0) {
                        last_user_msg = content;
                    } else if (i > 0 && strcmp(role, "system") == 0 && !rt_ctx_msg) {
                        rt_ctx_msg = content;
                    }
                }
            }

            size_t routed_cnt = 0;
            env->routed_tools = ai_tool_router_select(
                env->merged_tools, env->merged_tool_count, last_user_msg, rt_ctx_msg, &routed_cnt);
            if (env->routed_tools && routed_cnt > 0) {
                env->tools = env->routed_tools;
                env->tool_count = routed_cnt;
            } else {
                env->tools = env->merged_tools;
                env->tool_count = env->merged_tool_count;
            }
        }
    }
    if (!ctx->disable_tools && ctx->enable_coding_tools) {
        loop_filter_coding_tools(ctx, env);
    }

    /* 5. 组装初始消息结构数组 */
    char* skills_l1 = NULL;
    if (!ctx->disable_tools) {
        if (db_get_pool()) {
            skills_l1 = loop_build_skills_l1_prompt(db_get_pool(), ctx->user_id);
        } else if (ctx->enable_coding_tools && ctx->workspace_root[0]) {
            skills_l1 = coding_skills_build_l1_prompt(ctx->workspace_root);
        }
    }
    char* ws_prompt = NULL;
    char* subagents_l1 = NULL;
    char* routing_hint = NULL;
    if (ctx->enable_coding_tools) {
        if (ctx->runner_id[0]) {
            ws_prompt = coding_build_remote_workspace_prompt(
                ctx->workspace_root,
                ctx->sandbox_mode,
                ctx->approval_policy,
                ctx->runner_context[0] ? ctx->runner_context : NULL);
        } else if (ctx->workspace_root[0]) {
            ws_prompt = coding_build_workspace_prompt(
                ctx->workspace_root,
                ctx->plan_mode ? AI_SANDBOX_READ_ONLY : ctx->sandbox_mode,
                ctx->approval_policy);
        }
        if (ctx->plan_mode && ws_prompt &&
            strstr(ws_prompt, "[COLLABORATION MODE: PLAN]") == NULL) {
            const char* pp = coding_context_plan_mode_prompt();
            size_t      wl = strlen(ws_prompt);
            size_t      pl = strlen(pp);
            char*       nb = (char*)realloc(ws_prompt, wl + pl + 1);
            if (nb) {
                memcpy(nb + wl, pp, pl + 1);
                ws_prompt = nb;
            }
        }
        if (!ctx->disable_tools && ctx->subagent_depth == 0 && loop_has_subagent_tools(env)) {
            coding_subagent_auto_mode_t eff_auto =
                ctx->subagent_auto_mode[0]
                    ? coding_subagent_auto_mode_from_string(ctx->subagent_auto_mode)
                    : coding_subagent_get_auto_mode();
            subagents_l1 = coding_subagent_build_l1_prompt_ex(
                ctx->workspace_root, eff_auto, ctx->sandbox_mode, ctx->approval_policy);
            const char* last_user_prompt = NULL;
            size_t      msg_cnt = 0;
            if (ctx->messages && csilk_json_is_array(ctx->messages)) {
                msg_cnt = csilk_json_array_size(ctx->messages);
                for (size_t mi = msg_cnt; mi > 0; mi--) {
                    const csilk_json_t* it = csilk_json_array_get(ctx->messages, mi - 1);
                    const char*         r = it ? csilk_json_get_string(it, "role") : NULL;
                    const char*         c = it ? csilk_json_get_string(it, "content") : NULL;
                    if (r && strcmp(r, "user") == 0 && c && c[0]) {
                        last_user_prompt = c;
                        break;
                    }
                }
            }
            if (last_user_prompt) {
                size_t est_tok = ctx->messages ? coding_compact_estimate_history_tokens(ctx->messages) : 0;
                coding_subagent_route_input_t rin = {
                    .workspace_root = ctx->workspace_root,
                    .user_prompt = last_user_prompt,
                    .parent_sandbox = ctx->sandbox_mode,
                    .parent_approval = ctx->approval_policy,
                    .auto_mode = eff_auto,
                    .history_msg_count = msg_cnt,
                    .estimated_context_tokens = est_tok,
                    .context_window = coding_compact_resolve_context_window(ctx->context_window),
                    .subagent_depth = ctx->subagent_depth,
                };
                coding_subagent_route_t route;
                coding_subagent_route_task(&rin, &route);
                if (route.should_delegate) {
                    routing_hint = coding_subagent_build_routing_hint(&rin, &route);
                }
            }
        }
    }
    size_t json_msg_count = ctx->messages ? csilk_json_array_size(ctx->messages) : 0;
    env->mc = json_msg_count;
    if (env->mc > 0) {
        csilk_json_t* first_item = csilk_json_array_get(ctx->messages, 0);
        const char*   first_role = first_item ? csilk_json_get_string(first_item, "role") : NULL;
        bool          has_leading_sys = (first_role && strcmp(first_role, "system") == 0);

        if (has_leading_sys) {
            env->msgs = (csilk_ai_message_t*)calloc(env->mc, sizeof(csilk_ai_message_t));
            if (!env->msgs) {
                env->mc = 0;
                free(skills_l1);
                free(ws_prompt);
                free(subagents_l1);
                free(routing_hint);
                loop_cleanup_env(env);
                ai_runtime_status_set(&status,
                                      AI_RUNTIME_ERR_MODEL,
                                      "Out of memory allocating messages",
                                      "calloc failed for env->msgs");
                if (cbs && cbs->on_error) {
                    cbs->on_error(&status, user_data);
                }
                return status;
            }
            for (size_t i = 0; i < env->mc; i++) {
                csilk_json_t* item = csilk_json_array_get(ctx->messages, i);
                const char*   rc = item ? csilk_json_get_string(item, "content") : NULL;
                const char*   tcid = item ? csilk_json_get_string(item, "tool_call_id") : NULL;
                env->msgs[i] = (csilk_ai_message_t){
                    .role = loop_norm_role(item ? csilk_json_get_string(item, "role") : NULL),
                    .content = rc ? strdup(rc) : strdup(""),
                    .tool_call_id = (tcid && tcid[0]) ? strdup(tcid) : NULL,
                };
                if (strcmp(env->msgs[i].role, "assistant") == 0) {
                    loop_copy_json_tool_calls(item, &env->msgs[i]);
                }
            }
            if (env->msgs[0].content) {
                const char* guard = (strstr(env->msgs[0].content, "<untrusted_tool_result>") == NULL)
                                        ? (ctx->enable_coding_tools
                                               ? ai_get_coding_security_guardrail_prompt()
                                               : ai_get_security_guardrail_prompt())
                                        : "";
                const char* sk_block =
                    (skills_l1 && strstr(env->msgs[0].content, "[AVAILABLE AGENT SKILLS") == NULL)
                        ? skills_l1
                        : "";
                const char* ws_block =
                    (ws_prompt && strstr(env->msgs[0].content, "[WORKSPACE CONTEXT]") == NULL &&
                     strstr(env->msgs[0].content, "[REMOTE RUNNER WORKSPACE]") == NULL)
                        ? ws_prompt
                        : "";
                const char* sa_block =
                    (subagents_l1 &&
                     strstr(env->msgs[0].content, "[AVAILABLE SUBAGENT ROLES]") == NULL)
                        ? subagents_l1
                        : "";
                const char* rh_block =
                    (routing_hint &&
                     strstr(env->msgs[0].content, "[SUBAGENT AUTO-ROUTING HINT]") == NULL)
                        ? routing_hint
                        : "";
                if (guard[0] != '\0' || sk_block[0] != '\0' || ws_block[0] != '\0' ||
                    sa_block[0] != '\0' || rh_block[0] != '\0') {
                    size_t nlen = strlen(env->msgs[0].content) + strlen(guard) + strlen(sk_block) +
                                  strlen(ws_block) + strlen(sa_block) + strlen(rh_block) + 1;
                    char*  combined = (char*)malloc(nlen);
                    if (combined) {
                        snprintf(combined,
                                 nlen,
                                 "%s%s%s%s%s%s",
                                 env->msgs[0].content,
                                 guard,
                                 sk_block,
                                 ws_block,
                                 sa_block,
                                 rh_block);
                        free((void*)env->msgs[0].content);
                        env->msgs[0].content = combined;
                    }
                }
            }
        } else {
            env->mc = json_msg_count + 1;
            env->msgs = (csilk_ai_message_t*)calloc(env->mc, sizeof(csilk_ai_message_t));
            if (!env->msgs) {
                env->mc = 0;
                free(skills_l1);
                free(ws_prompt);
                free(subagents_l1);
                free(routing_hint);
                loop_cleanup_env(env);
                ai_runtime_status_set(&status,
                                      AI_RUNTIME_ERR_MODEL,
                                      "Out of memory allocating messages",
                                      "calloc failed for env->msgs");
                if (cbs && cbs->on_error) {
                    cbs->on_error(&status, user_data);
                }
                return status;
            }
            const char* base_prompt = (env->cfg && env->cfg->system_prompt[0])
                                          ? env->cfg->system_prompt
                                          : "You are a helpful AI assistant.";
            const char* guard = ctx->enable_coding_tools
                                    ? ai_get_coding_security_guardrail_prompt()
                                    : ai_get_security_guardrail_prompt();
            const char* sk_block = skills_l1 ? skills_l1 : "";
            const char* ws_block = ws_prompt ? ws_prompt : "";
            const char* sa_block = subagents_l1 ? subagents_l1 : "";
            const char* rh_block = routing_hint ? routing_hint : "";
            size_t      total_sys_len =
                strlen(base_prompt) + strlen(guard) + strlen(sk_block) + strlen(ws_block) +
                strlen(sa_block) + strlen(rh_block) + 1;
            char* sys_full = (char*)malloc(total_sys_len);
            if (sys_full) {
                snprintf(sys_full,
                         total_sys_len,
                         "%s%s%s%s%s%s",
                         base_prompt,
                         guard,
                         sk_block,
                         ws_block,
                         sa_block,
                         rh_block);
                env->msgs[0] = (csilk_ai_message_t){
                    .role = "system",
                    .content = sys_full,
                };
            } else {
                env->msgs[0] = (csilk_ai_message_t){
                    .role = "system",
                    .content = strdup(base_prompt),
                };
            }
            for (size_t i = 0; i < json_msg_count; i++) {
                csilk_json_t* item = csilk_json_array_get(ctx->messages, i);
                const char*   rc = item ? csilk_json_get_string(item, "content") : NULL;
                const char*   tcid = item ? csilk_json_get_string(item, "tool_call_id") : NULL;
                env->msgs[i + 1] = (csilk_ai_message_t){
                    .role = loop_norm_role(item ? csilk_json_get_string(item, "role") : NULL),
                    .content = rc ? strdup(rc) : strdup(""),
                    .tool_call_id = (tcid && tcid[0]) ? strdup(tcid) : NULL,
                };
                if (strcmp(env->msgs[i + 1].role, "assistant") == 0) {
                    loop_copy_json_tool_calls(item, &env->msgs[i + 1]);
                }
            }
        }
    } else {
        env->mc = 1;
        env->msgs = (csilk_ai_message_t*)calloc(env->mc, sizeof(csilk_ai_message_t));
        if (!env->msgs) {
            env->mc = 0;
            free(skills_l1);
            free(ws_prompt);
            free(subagents_l1);
            free(routing_hint);
            loop_cleanup_env(env);
            ai_runtime_status_set(&status,
                                  AI_RUNTIME_ERR_MODEL,
                                  "Out of memory allocating initial message",
                                  "calloc failed for env->msgs");
            if (cbs && cbs->on_error) {
                cbs->on_error(&status, user_data);
            }
            return status;
        }
        const char* base_prompt = (env->cfg && env->cfg->system_prompt[0])
                                      ? env->cfg->system_prompt
                                      : "You are a helpful AI assistant.";
        const char* guard = ctx->enable_coding_tools
                                ? ai_get_coding_security_guardrail_prompt()
                                : ai_get_security_guardrail_prompt();
        const char* sk_block = skills_l1 ? skills_l1 : "";
        const char* ws_block = ws_prompt ? ws_prompt : "";
        const char* sa_block = subagents_l1 ? subagents_l1 : "";
        const char* rh_block = routing_hint ? routing_hint : "";
        size_t      total_sys_len =
            strlen(base_prompt) + strlen(guard) + strlen(sk_block) + strlen(ws_block) +
            strlen(sa_block) + strlen(rh_block) + 1;
        char*       sys_full = (char*)malloc(total_sys_len);
        if (sys_full) {
            snprintf(sys_full,
                     total_sys_len,
                     "%s%s%s%s%s%s",
                     base_prompt,
                     guard,
                     sk_block,
                     ws_block,
                     sa_block,
                     rh_block);
            env->msgs[0] = (csilk_ai_message_t){
                .role = "system",
                .content = sys_full,
            };
        } else {
            env->msgs[0] = (csilk_ai_message_t){
                .role = "system",
                .content = strdup(base_prompt),
            };
        }
    }
    free(skills_l1);
    free(ws_prompt);
    free(subagents_l1);
    free(routing_hint);
    env->initial_mc = env->mc;

    /* 6. 链路追踪初始化 */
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
/* 消息持久化                                                                   */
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
/* Trace 结算                                                                   */
/* -------------------------------------------------------------------------- */

void
loop_finalize_trace(ai_trace_t*          trace,
                    int                  auto_created_trace,
                    csilk_db_pool_t*     pool,
                    double               eff_price_in,
                    double               eff_price_out,
                    int64_t              prompt_tokens,
                    int64_t              completion_tokens,
                    ai_runtime_status_t* status)
{
    if (!trace) {
        return;
    }
    ai_trace_set_price(trace, eff_price_in, eff_price_out);
    ai_trace_calculate_tokens_and_cost(trace, prompt_tokens, completion_tokens);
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
    if (auto_created_trace == 1) {
        ai_trace_destroy(trace);
    }
}

/* -------------------------------------------------------------------------- */
/* 终态通知                                                                     */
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

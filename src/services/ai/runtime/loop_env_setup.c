/**
 * @file loop_env_setup.c
 * @brief AI Runtime loop tool resolution and coding tool filtering.
 */
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/tool_router.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_context_priv.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/lsp/coding_lsp.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include <stdlib.h>
#include <string.h>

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
           strcmp(name, "send_to_agent") == 0 || strcmp(name, "send_input") == 0 ||
           strcmp(name, "wait_agent") == 0 || strcmp(name, "wait") == 0 ||
           strcmp(name, "list_agents") == 0 || strcmp(name, "close_agent") == 0 ||
           strcmp(name, "resume_agent") == 0 || strcmp(name, "spawn_agents_on_csv") == 0;
}

static bool
is_mcp_resource_tool(const char* name)
{
    if (!name) {
        return false;
    }
    return strcmp(name, "list_mcp_resources") == 0 ||
           strcmp(name, "list_mcp_resource_templates") == 0 ||
           strcmp(name, "read_mcp_resource") == 0;
}

static bool
is_main_agent_only_tool(const char* name)
{
    if (!name) {
        return false;
    }
    return strcmp(name, "update_plan") == 0 || strcmp(name, "save_memory") == 0 ||
           strcmp(name, "list_memories") == 0 || strcmp(name, "forget_memory") == 0 ||
           strcmp(name, "spawn_agents_on_csv") == 0 || strcmp(name, "resume_agent") == 0;
}

static bool
is_memory_mgmt_tool(const char* name)
{
    if (!name) {
        return false;
    }
    return strcmp(name, "save_memory") == 0 || strcmp(name, "list_memories") == 0 ||
           strcmp(name, "forget_memory") == 0;
}

static bool
loop_has_enabled_local_mcp(const ai_runtime_context_t* ctx, const loop_exec_env_t* env)
{
    if (env && env->local_mcp_tool_count > 0) {
        return true;
    }
    if (!ctx || !ctx->workspace_root[0]) {
        return false;
    }
    coding_local_mcp_server_info_t srvs[16];
    size_t                         n = coding_local_mcp_list_servers(ctx->workspace_root, srvs, 16);
    for (size_t i = 0; i < n; i++) {
        if (srvs[i].enabled) {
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

    bool mem_enabled = true;
    coding_context_priv_get_memories_config(&mem_enabled, NULL);
    bool hide_mcp_res = !loop_has_enabled_local_mcp(ctx, env);
    bool hide_apply_patch = (ctx->plan_mode || ctx->sandbox_mode == AI_SANDBOX_READ_ONLY);
    bool hide_lsp = !coding_lsp_is_enabled();
    bool hide_mem = !mem_enabled;
    bool need_filter = (ctx->subagent_depth > 0) || (ctx->allowed_tools[0] != '\0') ||
                       (ctx->disallowed_tools[0] != '\0') || hide_mcp_res || hide_apply_patch ||
                       hide_lsp || hide_mem;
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
        bool explicitly_allowed =
            (ctx->allowed_tools[0] != '\0' && csv_contains_tool_name(ctx->allowed_tools, nm));
        if (hide_apply_patch && strcmp(nm, "apply_patch") == 0 && !explicitly_allowed) {
            continue;
        }
        if (hide_lsp && strcmp(nm, "lsp_query") == 0 && !explicitly_allowed) {
            continue;
        }
        if (hide_mem && is_memory_mgmt_tool(nm) && !explicitly_allowed) {
            continue;
        }
        if (hide_mcp_res && is_mcp_resource_tool(nm) && !explicitly_allowed) {
            continue;
        }
        if (ctx->subagent_depth > 0 && ctx->allowed_tools[0] == '\0' &&
            is_main_agent_only_tool(nm)) {
            continue;
        }
        if (ctx->allowed_tools[0] != '\0' && !explicitly_allowed) {
            continue;
        }
        if (ctx->disallowed_tools[0] != '\0' &&
            csv_contains_tool_name(ctx->disallowed_tools, nm)) {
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

static csilk_ai_tool_t
make_csilk_tool_def(const ai_tool_t* tool)
{
    return (csilk_ai_tool_t){
        .type = "function",
        .function = {.name = tool->name,
                     .description = tool->description,
                     .parameters_json = tool->parameters_schema},
    };
}

void
loop_env_resolve_tools(const ai_runtime_context_t* ctx, loop_exec_env_t* env)
{
    /* 4. Resolve available tool set (unless tools are explicitly disabled, merge all MCP tools then dynamically filter subset by intent) */
    env->tool_count = ctx->disable_tools ? 0 : ctx->tool_count;
    env->tools = ctx->disable_tools ? NULL : ctx->tools;
    if (!ctx->disable_tools && !env->tools && env->tool_count == 0) {
        if (ctx->enable_coding_tools) {
            /* Coding Agent mode: inject all built-in Coding tools (optionally keep user MCP/general tools), skip intent trimming */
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
                const ai_tool_t* ws_search =
                    ctx->enable_web_search ? ai_tool_find("web_search") : NULL;
                const ai_tool_t* ws_fetch =
                    ctx->enable_web_search ? ai_tool_find("fetch_webpage") : NULL;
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
                            combined[pos++] = make_csilk_tool_def(sk_use);
                        }
                        if (sk_list) {
                            combined[pos++] = make_csilk_tool_def(sk_list);
                        }
                        if (ws_search) {
                            combined[pos++] = make_csilk_tool_def(ws_search);
                        }
                        if (ws_fetch) {
                            combined[pos++] = make_csilk_tool_def(ws_fetch);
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
}

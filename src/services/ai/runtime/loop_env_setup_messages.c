/**
 * @file loop_env_setup_messages.c
 * @brief Initial runtime message array assembly, role normalization, and tool-call history hydration.
 */
#include "services/ai/runtime/loop_env_setup_priv.h"
#include "services/ai/runtime/loop.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static char*
build_full_system_prompt(const char* base_prompt,
                         const char* guard,
                         const char* sk_block,
                         const char* sa_block,
                         const char* web_block,
                         const char* ws_block,
                         const char* rh_block)
{
    size_t total_len = strlen(base_prompt) + strlen(guard) + strlen(sk_block) + strlen(sa_block) +
                       strlen(web_block) + strlen(ws_block) + strlen(rh_block) + 1;
    char*  sys_full = (char*)malloc(total_len);
    if (!sys_full) {
        return strdup(base_prompt);
    }
    snprintf(sys_full,
             total_len,
             "%s%s%s%s%s%s%s",
             base_prompt,
             guard,
             sk_block,
             sa_block,
             web_block,
             ws_block,
             rh_block);
    return sys_full;
}

static void
hydrate_json_messages(csilk_json_t*       src,
                      size_t              count,
                      csilk_ai_message_t* dst,
                      size_t              dst_offset)
{
    for (size_t i = 0; i < count; i++) {
        csilk_json_t* item = csilk_json_array_get(src, i);
        const char*   rc = item ? csilk_json_get_string(item, "content") : NULL;
        const char*   tcid = item ? csilk_json_get_string(item, "tool_call_id") : NULL;
        dst[dst_offset + i] = (csilk_ai_message_t){
            .role = loop_norm_role(item ? csilk_json_get_string(item, "role") : NULL),
            .content = rc ? strdup(rc) : strdup(""),
            .tool_call_id = (tcid && tcid[0]) ? strdup(tcid) : NULL,
        };
        if (strcmp(dst[dst_offset + i].role, "assistant") == 0) {
            loop_copy_json_tool_calls(item, &dst[dst_offset + i]);
        }
    }
}

int
loop_env_build_messages(const ai_runtime_context_t* ctx, loop_exec_env_t* env)
{
    /* 5. Assemble the initial message structure array */
    char* skills_l1 = NULL;
    char* ws_prompt = NULL;
    char* subagents_l1 = NULL;
    char* routing_hint = NULL;
    bool  has_web_tools = false;
    loop_env_setup_priv_build_prompt_blocks(
        ctx, env, &skills_l1, &ws_prompt, &subagents_l1, &routing_hint, &has_web_tools);

    const char* web_prompt_text = loop_env_setup_priv_web_tools_prompt();
    size_t      json_msg_count = ctx->messages ? csilk_json_array_size(ctx->messages) : 0;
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
                return -1;
            }
            hydrate_json_messages(ctx->messages, env->mc, env->msgs, 0);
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
                const char* web_block =
                    (has_web_tools && strstr(env->msgs[0].content, "[WEB TOOLS]") == NULL)
                        ? web_prompt_text
                        : "";
                if (guard[0] != '\0' || sk_block[0] != '\0' || ws_block[0] != '\0' ||
                    sa_block[0] != '\0' || web_block[0] != '\0') {
                    char* combined = build_full_system_prompt(
                        env->msgs[0].content, guard, sk_block, sa_block, web_block, ws_block, "");
                    if (combined) {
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
                return -1;
            }
            const char* base_prompt = (env->cfg && env->cfg->system_prompt[0])
                                          ? env->cfg->system_prompt
                                          : "You are a helpful AI assistant.";
            const char* guard = ctx->enable_coding_tools
                                    ? ai_get_coding_security_guardrail_prompt()
                                    : ai_get_security_guardrail_prompt();
            env->msgs[0] = (csilk_ai_message_t){
                .role = "system",
                .content = build_full_system_prompt(base_prompt,
                                                    guard,
                                                    skills_l1 ? skills_l1 : "",
                                                    subagents_l1 ? subagents_l1 : "",
                                                    has_web_tools ? web_prompt_text : "",
                                                    ws_prompt ? ws_prompt : "",
                                                    ""),
            };
            hydrate_json_messages(ctx->messages, json_msg_count, env->msgs, 1);
        }
        /* Append the volatile routing_hint to the last user message to avoid polluting the system prompt and breaking the prefix cache */
        if (routing_hint && routing_hint[0]) {
            for (size_t i = env->mc; i > 0; i--) {
                size_t idx = i - 1;
                if (env->msgs[idx].role && strcmp(env->msgs[idx].role, "user") == 0 &&
                    env->msgs[idx].content &&
                    strstr(env->msgs[idx].content, "[SUBAGENT AUTO-ROUTING HINT]") == NULL) {
                    size_t ulen = strlen(env->msgs[idx].content) + strlen(routing_hint) + 1;
                    char*  ucomb = (char*)malloc(ulen);
                    if (ucomb) {
                        snprintf(ucomb, ulen, "%s%s", env->msgs[idx].content, routing_hint);
                        free((void*)env->msgs[idx].content);
                        env->msgs[idx].content = ucomb;
                    }
                    break;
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
            return -1;
        }
        const char* base_prompt = (env->cfg && env->cfg->system_prompt[0])
                                      ? env->cfg->system_prompt
                                      : "You are a helpful AI assistant.";
        const char* guard = ctx->enable_coding_tools
                                ? ai_get_coding_security_guardrail_prompt()
                                : ai_get_security_guardrail_prompt();
        env->msgs[0] = (csilk_ai_message_t){
            .role = "system",
            .content = build_full_system_prompt(base_prompt,
                                                guard,
                                                skills_l1 ? skills_l1 : "",
                                                subagents_l1 ? subagents_l1 : "",
                                                has_web_tools ? web_prompt_text : "",
                                                ws_prompt ? ws_prompt : "",
                                                routing_hint ? routing_hint : ""),
        };
    }
    free(skills_l1);
    free(ws_prompt);
    free(subagents_l1);
    free(routing_hint);
    env->initial_mc = env->mc;

    return 0;
}

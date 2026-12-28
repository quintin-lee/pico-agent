/**
 * @file loop_dispatch.c
 * @brief AI Runtime tool dispatch layer: mixed parallel/serial batching, same-argument deduplication,
 *        assistant message appending, and stateless network tool detection.
 */
#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/tool_args_repair.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/sandbox/coding_sandbox_exec_policy.h"
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* Same-argument deduplication helper                                         */
/* -------------------------------------------------------------------------- */

uint64_t
loop_dispatch_call_hash(const char* name, const char* args)
{
    uint64_t    h = 1469598103934665603ULL; /* FNV-1a 64bit */
    const char* p = name ? name : "";
    while (*p) {
        h ^= (unsigned char)*p++;
        h *= 1099511628211ULL;
    }
    h ^= 0x1f;
    h *= 1099511628211ULL;
    p = args ? args : "";
    while (*p) {
        h ^= (unsigned char)*p++;
        h *= 1099511628211ULL;
    }
    return h;
}

bool
loop_dispatch_is_stateful_orchestration_tool(const char* name)
{
    if (!name) {
        return false;
    }
    return (strcmp(name, "delegate_task") == 0 ||
            strcmp(name, "spawn_agent") == 0 ||
            strcmp(name, "send_to_agent") == 0 ||
            strcmp(name, "wait_agent") == 0 ||
            strcmp(name, "list_agents") == 0);
}

bool
loop_dispatch_is_mutating_cache_invalidator(const char* name)
{
    if (!name) {
        return false;
    }
    return (coding_tool_is_shell_exec_family(name) ||
            strcmp(name, "shell_stop") == 0 ||
            strcmp(name, "apply_patch") == 0 ||
            strcmp(name, "delegate_task") == 0 ||
            strcmp(name, "spawn_agent") == 0 ||
            strcmp(name, "send_to_agent") == 0 ||
            strcmp(name, "wait_agent") == 0);
}

int
loop_dispatch_call_seen(const uint64_t* hashes, size_t count, uint64_t h)
{
    for (size_t i = 0; i < count; i++) {
        if (hashes[i] == h) {
            return 1;
        }
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Stateless network tool detection                                           */
/* -------------------------------------------------------------------------- */

bool
is_stateless_network_tool(const char* name)
{
    if (!name) {
        return false;
    }
    return (strcmp(name, "web_search") == 0 || strcmp(name, "fetch_webpage") == 0);
}

bool
ai_parallel_batch_eligible(const char* const* names, size_t count)
{
    if (!names || count == 0 || count > 8) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (is_stateless_network_tool(names[i])) {
            continue;
        }
        const ai_tool_t* reg = names[i] ? ai_tool_find(names[i]) : NULL;
        if (reg && reg->parallel_safe) {
            continue;
        }
        return false;
    }
    return true;
}

size_t
ai_loop_partition_tool_runs(const bool*             eligible,
                            size_t                  n_calls,
                            ai_tool_dispatch_run_t* out_runs)
{
    if (!eligible || !out_runs || n_calls == 0) {
        return 0;
    }
    size_t run_count = 0;
    size_t i = 0;
    while (i < n_calls) {
        if (eligible[i]) {
            size_t j = i + 1;
            while (j < n_calls && eligible[j]) {
                j++;
            }
            if (j - i >= 2) {
                out_runs[run_count++] = (ai_tool_dispatch_run_t){
                    .start = i,
                    .count = j - i,
                    .parallel = true,
                };
            } else {
                out_runs[run_count++] = (ai_tool_dispatch_run_t){
                    .start = i,
                    .count = 1,
                    .parallel = false,
                };
            }
            i = j;
        } else {
            out_runs[run_count++] = (ai_tool_dispatch_run_t){
                .start = i,
                .count = 1,
                .parallel = false,
            };
            i++;
        }
    }
    return run_count;
}

/* -------------------------------------------------------------------------- */
/* Assistant message appending                                                */
/* -------------------------------------------------------------------------- */

size_t
loop_append_assistant_tool_message(csilk_ai_message_t**  msgs_ptr,
                                   size_t*               mc_ptr,
                                   const char*           content,
                                   csilk_ai_tool_call_t* tool_calls,
                                   size_t                tool_call_count)
{
    if (!msgs_ptr || !mc_ptr || (tool_call_count > 0 && !tool_calls)) {
        return (size_t)-1;
    }
    if (*mc_ptr > (SIZE_MAX / sizeof(csilk_ai_message_t)) - 1) {
        return (size_t)-1;
    }
    size_t               mc = *mc_ptr + 1;
    csilk_ai_message_t* new_msgs =
        (csilk_ai_message_t*)realloc(*msgs_ptr, sizeof(csilk_ai_message_t) * mc);
    if (!new_msgs) {
        return (size_t)-1;
    }
    *msgs_ptr = new_msgs;

    char*                 msg_content = content ? strdup(content) : strdup("");
    csilk_ai_tool_call_t* calls =
        (tool_call_count > 0) ? (csilk_ai_tool_call_t*)calloc(tool_call_count,
                                                              sizeof(csilk_ai_tool_call_t))
                              : NULL;
    if (!msg_content || (tool_call_count > 0 && !calls)) {
        free(msg_content);
        free(calls);
        return (size_t)-1;
    }

    for (size_t j = 0; j < tool_call_count; j++) {
        calls[j].id = tool_calls[j].id ? strdup(tool_calls[j].id) : strdup("");
        calls[j].name = tool_calls[j].name ? strdup(tool_calls[j].name) : strdup("");
        calls[j].arguments =
            tool_calls[j].arguments ? strdup(tool_calls[j].arguments) : strdup("{}");
        if (!calls[j].id || !calls[j].name || !calls[j].arguments) {
            for (size_t k = 0; k <= j; k++) {
                free(calls[k].id);
                free(calls[k].name);
                free(calls[k].arguments);
            }
            free(calls);
            free(msg_content);
            return (size_t)-1;
        }
    }

    (*msgs_ptr)[mc - 1] = (csilk_ai_message_t){
        .role = "assistant",
        .content = msg_content,
        .tool_call_id = NULL,
        .tool_call_count = tool_call_count,
        .tool_calls = calls,
    };
    *mc_ptr = mc;
    return mc - 1; /* asst_idx */
}

/* -------------------------------------------------------------------------- */
/* Mixed-batch parallel/serial segmented dispatch                             */
/* -------------------------------------------------------------------------- */

void
loop_dispatch_mixed_tools(csilk_db_pool_t*              pool,
                          ai_runtime_context_t*         ctx,
                          csilk_ai_tool_call_t*         tool_calls,
                          size_t                        n_calls,
                          ai_trace_t*                   trace,
                          const ai_runtime_callbacks_t* cbs,
                          void*                         user_data,
                          csilk_json_t*                 tc_record,
                          uint64_t*                     seen_hashes,
                          size_t*                       seen_count,
                          csilk_ai_message_t**          msgs_ptr,
                          size_t*                       mc_ptr)
{
    if (!ctx || !tool_calls || n_calls == 0 || !msgs_ptr || !mc_ptr) {
        return;
    }
    if (n_calls == 1) {
        loop_dispatch_sequential_tools(pool,
                                       ctx,
                                       tool_calls,
                                       1,
                                       trace,
                                       cbs,
                                       user_data,
                                       tc_record,
                                       seen_hashes,
                                       seen_count,
                                       msgs_ptr,
                                       mc_ptr);
        return;
    }

    bool                   stack_elig[64];
    ai_tool_dispatch_run_t stack_runs[64];
    bool*                  elig = stack_elig;
    ai_tool_dispatch_run_t* runs = stack_runs;
    bool                   heap_alloc = false;
    if (n_calls > 64) {
        elig = (bool*)calloc(n_calls, sizeof(bool));
        runs = (ai_tool_dispatch_run_t*)calloc(n_calls, sizeof(ai_tool_dispatch_run_t));
        if (!elig || !runs) {
            free(elig);
            free(runs);
            loop_dispatch_sequential_tools(pool,
                                           ctx,
                                           tool_calls,
                                           n_calls,
                                           trace,
                                           cbs,
                                           user_data,
                                           tc_record,
                                           seen_hashes,
                                           seen_count,
                                           msgs_ptr,
                                           mc_ptr);
            return;
        }
        heap_alloc = true;
    }

    for (size_t i = 0; i < n_calls; i++) {
        elig[i] = false;
        const char* name = tool_calls[i].name;
        if (!name || !name[0]) {
            continue;
        }
        bool is_net = is_stateless_network_tool(name);
        const ai_tool_t* reg = ai_tool_find(name);
        bool is_psafe = is_net || (reg && reg->parallel_safe);
        if (reg && reg->is_coding_tool) {
            if (ai_runtime_coding_tools_gate_blocked(ctx->enable_coding_tools,
                                                     ctx->workspace_root,
                                                     ctx->runner_id)) {
                continue;
            }
            csilk_json_t* args = ai_tool_args_parse_or_repair(tool_calls[i].arguments, NULL);
            if (args) {
                /* Only one-shot shell_exec/shell_command (never stateful exec_command or
                 * shell_start) may join a parallel batch, and only when the exec-policy
                 * classifier deems the call safe read-only without escalation/network/login. */
                if (!is_psafe && coding_tool_is_shell_oneshot_family(name) &&
                    coding_exec_policy_shell_parallel_eligible(args)) {
                    is_psafe = true;
                }
                if (is_psafe &&
                    !coding_exec_policy_needs_approval(name,
                                                       args,
                                                       ctx->sandbox_mode,
                                                       ctx->approval_policy,
                                                       ctx->approval_cache,
                                                       NULL,
                                                       0,
                                                       NULL,
                                                       0)) {
                    elig[i] = true;
                }
            }
            if (args) {
                csilk_json_free(args);
            }
        } else if (is_psafe) {
            elig[i] = true;
        }
    }

    size_t run_count = ai_loop_partition_tool_runs(elig, n_calls, runs);
    for (size_t r = 0; r < run_count; r++) {
        if (ctx->cancel_token && *ctx->cancel_token) {
            break;
        }
        if (runs[r].parallel) {
            loop_dispatch_parallel_tools(ctx,
                                         &tool_calls[runs[r].start],
                                         runs[r].count,
                                         trace,
                                         cbs,
                                         user_data,
                                         tc_record,
                                         seen_hashes,
                                         seen_count,
                                         msgs_ptr,
                                         mc_ptr);
        } else {
            loop_dispatch_sequential_tools(pool,
                                           ctx,
                                           &tool_calls[runs[r].start],
                                           runs[r].count,
                                           trace,
                                           cbs,
                                           user_data,
                                           tc_record,
                                           seen_hashes,
                                           seen_count,
                                           msgs_ptr,
                                           mc_ptr);
        }
    }

    if (heap_alloc) {
        free(elig);
        free(runs);
    }
}

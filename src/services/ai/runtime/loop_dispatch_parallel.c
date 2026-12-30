/**
 * @file loop_dispatch_parallel.c
 * @brief AI Runtime parallel tool worker, two-tool batch helper, and parallel tool dispatch barrier.
 */
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/policy/policy.h"
#include "services/ai/policy/risk.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/tool_args_repair.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_execution_policy.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/ai_tools.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* -------------------------------------------------------------------------- */
/* Parallel Worker                                                            */
/* -------------------------------------------------------------------------- */

static void*
ai_parallel_tool_worker(void* arg)
{
    ai_parallel_task_t*    task = (ai_parallel_task_t*)arg;
    mf_sse_async_handle_t* prev_sse = NULL;
    if (task->sse_handle) {
        prev_sse = mf_sse_async_bind_current(task->sse_handle);
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    ai_tool_coding_exec_opts_t coding_opts = {
        .workspace_root = task->workspace_root,
        .extra_writable_dirs = task->extra_writable_dir_count > 0 ? task->extra_writable_dirs : NULL,
        .extra_writable_dir_count = task->extra_writable_dir_count,
        .sandbox_mode = task->sandbox_mode,
        .approval_policy = task->approval_policy,
        .execution_policy = task->execution_policy,
        .tool_call_id = task->tool_call_id,
        .task_session_id = task->task_session_id,
        .runner_id = task->runner_id,
        .provider_id = task->provider_id,
        .model_name = task->model_name,
        .enable_web_search = task->enable_web_search,
        .subagent_depth = task->subagent_depth,
        .subagent_max_depth = task->subagent_max_depth,
        .subagent_id = task->subagent_id,
        .parent_messages = task->parent_messages,
        .on_output_chunk = task->cbs ? task->cbs->on_tool_output_chunk : NULL,
        .on_file_diff = task->cbs ? task->cbs->on_file_diff : NULL,
        .on_plan_update = task->cbs ? task->cbs->on_plan_update : NULL,
        .on_user_input_request = task->cbs ? task->cbs->on_user_input_request : NULL,
        .callback_udata = task->cb_udata,
    };
    const bool has_coding = (task->workspace_root[0] != '\0' || task->runner_id[0] != '\0');
    task->result_str = ai_tools_execute_with_coding(NULL,
                                                    task->user_id,
                                                    task->session_id,
                                                    task->args,
                                                    task->tool_name,
                                                    task->cancel_token,
                                                    task->metadata,
                                                    has_coding ? &coding_opts : NULL);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    task->span_ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    task->executed = true;
    task->success = (task->result_str != NULL);
    if (!task->result_str) {
        task->result_str = strdup("{\"error\":\"tool execution failed\"}");
    }
    if (task->sse_handle) {
        mf_sse_async_unbind_current(task->sse_handle, prev_sse);
        task->sse_handle = NULL;
    }
    return NULL;
}

/* Two-tool parallel batch execution (test and high-level helper) */
int
ai_tools_execute_parallel_batch(int64_t             user_id,
                                int64_t             session_id,
                                const char*         name1,
                                const csilk_json_t* a1,
                                const char*         name2,
                                const csilk_json_t* a2,
                                char**              out1,
                                char**              out2)
{
    const char* names[2] = {name1, name2};
    if (!ai_parallel_batch_eligible(names, 2)) {
        if (out1) {
            *out1 = ai_tools_execute_parsed_cancel(
                NULL, user_id, session_id, (csilk_json_t*)a1, name1, NULL, NULL);
        }
        if (out2) {
            *out2 = ai_tools_execute_parsed_cancel(
                NULL, user_id, session_id, (csilk_json_t*)a2, name2, NULL, NULL);
        }
        return 0;
    }
    ai_parallel_task_t tasks[2];
    memset(tasks, 0, sizeof(tasks));
    tasks[0].user_id = user_id;
    tasks[0].session_id = session_id;
    tasks[0].tool_name = (char*)name1;
    tasks[0].args = (csilk_json_t*)a1;
    tasks[1].user_id = user_id;
    tasks[1].session_id = session_id;
    tasks[1].tool_name = (char*)name2;
    tasks[1].args = (csilk_json_t*)a2;

    pthread_t threads[2];
    bool      started[2] = {false, false};
    if (pthread_create(&threads[0], NULL, ai_parallel_tool_worker, &tasks[0]) == 0) {
        started[0] = true;
    } else {
        ai_parallel_tool_worker(&tasks[0]);
    }
    if (pthread_create(&threads[1], NULL, ai_parallel_tool_worker, &tasks[1]) == 0) {
        started[1] = true;
    } else {
        ai_parallel_tool_worker(&tasks[1]);
    }
    if (started[0]) {
        pthread_join(threads[0], NULL);
    }
    if (started[1]) {
        pthread_join(threads[1], NULL);
    }

    if (out1) {
        *out1 = tasks[0].result_str;
    } else {
        free(tasks[0].result_str);
    }
    if (out2) {
        *out2 = tasks[1].result_str;
    } else {
        free(tasks[1].result_str);
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Parallel tool dispatch                                                     */
/* -------------------------------------------------------------------------- */

#define LOOP_MAX_PARALLEL_TOOLS 8

void
loop_dispatch_parallel_tools(ai_runtime_context_t*         ctx,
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

    for (size_t offset = 0; offset < n_calls; offset += LOOP_MAX_PARALLEL_TOOLS) {
        if (ctx->cancel_token && *ctx->cancel_token) {
            break;
        }
        size_t chunk_calls = n_calls - offset;
        if (chunk_calls > LOOP_MAX_PARALLEL_TOOLS) {
            chunk_calls = LOOP_MAX_PARALLEL_TOOLS;
        }

        ai_parallel_task_t tasks[LOOP_MAX_PARALLEL_TOOLS];
        memset(tasks, 0, sizeof(tasks));

        /* 1. Main-thread order-preserving pre-evaluation (Pre-evaluation & Policy Check) */
        size_t prepared = 0;
        for (size_t t = 0; t < chunk_calls; t++) {
            if (ctx->cancel_token && *ctx->cancel_token) {
                break;
            }
            prepared = t + 1;
            csilk_ai_tool_call_t* tc = &tool_calls[offset + t];
            tasks[t].call_idx = offset + t;
            tasks[t].user_id = ctx->user_id;
            tasks[t].session_id = ctx->session_id;
            snprintf(tasks[t].task_session_id,
                     sizeof(tasks[t].task_session_id),
                     "%s",
                     ctx->compact_session_id);
            tasks[t].cancel_token = ctx->cancel_token;
            tasks[t].metadata = ctx->metadata;
            snprintf(tasks[t].workspace_root,
                     sizeof(tasks[t].workspace_root),
                     "%s",
                     ctx->workspace_root);
            for (size_t ei = 0;
                 ei < ctx->extra_writable_dir_count && ei < AI_MAX_EXTRA_WRITABLE_DIRS;
                 ei++) {
                tasks[t].extra_writable_dirs[ei] = ctx->extra_writable_dirs[ei];
            }
            /* Clamp the count to what was actually copied: passing an unclamped
             * count would make workers read uninitialized slots downstream. */
            tasks[t].extra_writable_dir_count =
                ctx->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS
                    ? ctx->extra_writable_dir_count
                    : AI_MAX_EXTRA_WRITABLE_DIRS;
            tasks[t].sandbox_mode = ctx->sandbox_mode;
            tasks[t].approval_policy = ctx->approval_policy;
            tasks[t].execution_policy = ctx->turn_execution_policy;
            snprintf(tasks[t].runner_id, sizeof(tasks[t].runner_id), "%s", ctx->runner_id);
            snprintf(tasks[t].provider_id, sizeof(tasks[t].provider_id), "%s", ctx->provider_id);
            snprintf(tasks[t].model_name, sizeof(tasks[t].model_name), "%s", ctx->model_name);
            tasks[t].enable_web_search = ctx->enable_web_search;
            tasks[t].subagent_depth = ctx->subagent_depth;
            tasks[t].subagent_max_depth = ctx->subagent_max_depth;
            snprintf(tasks[t].subagent_id, sizeof(tasks[t].subagent_id), "%s", ctx->subagent_id);
            tasks[t].parent_messages = ctx->messages;
            tasks[t].cbs = cbs;
            tasks[t].cb_udata = user_data;
            strncpy(
                tasks[t].tool_call_id, tc->id ? tc->id : "", sizeof(tasks[t].tool_call_id) - 1);
            tasks[t].tool_name = strdup(tc->name ? tc->name : "");
            tasks[t].raw_arguments = strdup(tc->arguments ? tc->arguments : "{}");
            if (cbs && cbs->on_tool_call) {
                cbs->on_tool_call(tc->id, tc->name, tc->arguments, user_data);
            }

            tasks[t].args = ai_tool_args_parse_or_repair(tasks[t].raw_arguments, NULL);
            if (!tasks[t].args) {
                /* Malformed or non-Object tool arguments: return a JSON error rather than silently falling back to an empty object,
                 * and ensure on_tool_call is paired and sent first so the frontend displays the tool card */
                size_t        elen = 0;
                csilk_json_t* err_obj = csilk_json_object();
                csilk_json_add_string(err_obj, "error", "invalid_tool_arguments");
                csilk_json_add_string(err_obj,
                                      "reason",
                                      "tool arguments are not valid JSON; re-invoke with well-formed arguments");
                tasks[t].result_str = csilk_json_serialize(err_obj, &elen);
                csilk_json_free(err_obj);
                tasks[t].args = csilk_json_object(); /* Keep policy evaluation available */
                tasks[t].executed = false;
                continue;
            }

            const ai_tool_t* reg_tool = tasks[t].tool_name ? ai_tool_find(tasks[t].tool_name) : NULL;
            if (reg_tool && reg_tool->internal_only) {
                tasks[t].result_str =
                    strdup("{\"error\":\"internal_only_tool\",\"reason\":\"confirm_* tools cannot "
                           "be invoked directly by model\"}");
                tasks[t].executed = false;
                continue;
            }
            if (reg_tool && reg_tool->is_coding_tool) {
                if (ai_runtime_coding_tools_gate_blocked(ctx->enable_coding_tools,
                                                         ctx->workspace_root,
                                                         ctx->runner_id)) {
                    tasks[t].result_str = ai_runtime_coding_tools_gate_error_json();
                    tasks[t].executed = false;
                    continue;
                }
                char exec_policy_reason[256] = {0};
                if (coding_exec_policy_tool_blocked(ctx->turn_execution_policy,
                                                    tasks[t].tool_name,
                                                    tasks[t].args,
                                                    exec_policy_reason,
                                                    sizeof(exec_policy_reason))) {
                    tasks[t].result_str = coding_exec_policy_blocked_json(exec_policy_reason);
                    tasks[t].executed = false;
                    continue;
                }
                if (coding_exec_policy_needs_approval(tasks[t].tool_name,
                                                      tasks[t].args,
                                                      ctx->sandbox_mode,
                                                      ctx->approval_policy,
                                                      ctx->approval_cache,
                                                      NULL, 0, NULL, 0)) {
                    tasks[t].result_str = strdup(
                        "{\"error\":\"approval_required\",\"reason\":\"tool requires interactive approval and cannot run in parallel batch\"}");
                    tasks[t].executed = false;
                    continue;
                }
            }

            ai_policy_decision_t* decision = ai_policy_evaluate_ctx(ctx->user_id,
                                                                    ctx->session_id,
                                                                    tasks[t].tool_name,
                                                                    tasks[t].args,
                                                                    AI_RISK_NO_OVERRIDE,
                                                                    ctx->workspace_root,
                                                                    true);

            if (!decision || !decision->allowed) {
                csilk_json_t* err_obj = csilk_json_object();
                csilk_json_add_string(err_obj, "error", "policy_denied");
                csilk_json_add_string(err_obj,
                                      "reason",
                                      (decision && decision->reason[0]) ? decision->reason
                                                                        : "Tool blocked by policy");
                size_t elen = 0;
                tasks[t].result_str = csilk_json_serialize(err_obj, &elen);
                csilk_json_free(err_obj);
                tasks[t].executed = false;
            } else if (decision->requires_confirmation &&
                       !(reg_tool && reg_tool->is_coding_tool) &&
                       !ai_tool_requires_id(tasks[t].tool_name)) {
                tasks[t].result_str =
                    strdup("{\"error\":\"confirmation_required\",\"note\":\"this action needs "
                           "explicit user approval before it can run\"}");
                tasks[t].executed = false;
            } else if (!loop_dispatch_is_stateful_orchestration_tool(tasks[t].tool_name)) {
                uint64_t call_hash = loop_dispatch_call_hash(tasks[t].tool_name, tasks[t].raw_arguments);
                if (loop_dispatch_call_seen(seen_hashes, *seen_count, call_hash)) {
                    tasks[t].result_str =
                        strdup("{\"error\":\"duplicate_call\",\"note\":\"identical tool call "
                               "already executed in this run; reuse the previous result or "
                               "answer directly\"}");
                    tasks[t].executed = false;
                } else {
                    if (*seen_count < LOOP_DUP_CALL_SLOTS) {
                        seen_hashes[(*seen_count)++] = call_hash;
                    }
                }
            }
            if (decision) {
                ai_policy_decision_free(decision);
            }
            if (!tasks[t].result_str && ctx->enable_coding_tools) {
                char block_reason[512] = {0};
                if (!coding_hooks_run_pre_tool_cancel(ctx->workspace_root,
                                                      tasks[t].tool_name,
                                                      tasks[t].raw_arguments,
                                                      ctx->cancel_token,
                                                      block_reason,
                                                      sizeof(block_reason))) {
                    csilk_json_t* err_obj = csilk_json_object();
                    csilk_json_add_string(err_obj, "error", "blocked_by_hook");
                    csilk_json_add_string(err_obj,
                                          "reason",
                                          block_reason[0] ? block_reason : "Blocked by PreToolUse hook");
                    size_t elen = 0;
                    tasks[t].result_str = csilk_json_serialize(err_obj, &elen);
                    csilk_json_free(err_obj);
                    tasks[t].executed = false;
                }
            }
        }

        if (prepared == 0) {
            break;
        }
        /* 2. Parallel Worker execution (heap-allocated thread handles to avoid 8x8MB virtual stack frames) */
        pthread_t* threads = (pthread_t*)malloc(sizeof(pthread_t) * prepared);
        bool*      spawned = (bool*)calloc(prepared, sizeof(bool));
        if (!threads || !spawned) {
            /* Fall back to serial execution on allocation failure */
            free(threads);
            free(spawned);
            threads = NULL;
            spawned = NULL;
            for (size_t t = 0; t < prepared; t++) {
                if (!tasks[t].result_str) {
                    ai_parallel_tool_worker(&tasks[t]);
                }
            }
            goto parallel_done;
        }
        for (size_t t = 0; t < prepared; t++) {
            if (!tasks[t].result_str) {
                tasks[t].sse_handle = mf_sse_async_capture_current();
                if (pthread_create(&threads[t], NULL, ai_parallel_tool_worker, &tasks[t]) == 0) {
                    spawned[t] = true;
                } else {
                    ai_parallel_tool_worker(&tasks[t]);
                }
            }
        }
        for (size_t t = 0; t < prepared; t++) {
            if (spawned[t]) {
                pthread_join(threads[t], NULL);
            }
        }
    parallel_done:
        free(threads);
        free(spawned);

        /* 3. Main-thread order-preserving convergence barrier */
        bool batch_mutated = false;
        for (size_t t = 0; t < prepared; t++) {
            if (tasks[t].executed) {
                if (loop_dispatch_is_mutating_cache_invalidator(tasks[t].tool_name)) {
                    batch_mutated = true;
                }
                ai_runtime_limits_record_tool_call(&ctx->stats, 1);
                if (ctx->enable_coding_tools && !(ctx->cancel_token && *ctx->cancel_token)) {
                    coding_hooks_run_post_tool(ctx->workspace_root,
                                               tasks[t].tool_name,
                                               tasks[t].raw_arguments,
                                               tasks[t].result_str,
                                               !tasks[t].success,
                                               tasks[t].span_ms);
                }
            }
            if (trace) {
                ai_trace_add_tool_span(trace,
                                       tasks[t].tool_name ? tasks[t].tool_name : "",
                                       tasks[t].span_ms,
                                       tasks[t].result_str ? strlen(tasks[t].result_str) : 0,
                                       tasks[t].success);
            }
            if (cbs && cbs->on_tool_result) {
                cbs->on_tool_result(tasks[t].tool_call_id,
                                    tasks[t].tool_name,
                                    tasks[t].result_str ? tasks[t].result_str : "{}",
                                    user_data);
            }
            csilk_json_t* rec = csilk_json_object();
            if (rec) {
                csilk_json_add_string(rec, "id", tasks[t].tool_call_id);
                csilk_json_add_string(rec, "name", tasks[t].tool_name ? tasks[t].tool_name : "");
                csilk_json_add_string(
                    rec, "arguments", tasks[t].raw_arguments ? tasks[t].raw_arguments : "");
                csilk_json_add_string(
                    rec, "result", tasks[t].result_str ? tasks[t].result_str : "");
                csilk_json_array_append(tc_record, rec);
            }

            char* clamped = loop_clamp_tool_result_for_tool(tasks[t].tool_name, tasks[t].result_str);
            char* isolated = ai_sanitize_untrusted_content(tasks[t].tool_name, clamped);
            free(clamped);

            char*  tc_id_dup = strdup(tasks[t].tool_call_id);
            size_t mc = *mc_ptr + 1;
            csilk_ai_message_t* new_msgs =
                (csilk_ai_message_t*)realloc(*msgs_ptr, sizeof(csilk_ai_message_t) * mc);
            if (new_msgs && tc_id_dup && isolated) {
                *msgs_ptr = new_msgs;
                (*msgs_ptr)[mc - 1] = (csilk_ai_message_t){
                    .role = "tool",
                    .content = isolated,
                    .tool_call_id = tc_id_dup,
                    .tool_calls = NULL,
                    .tool_call_count = 0,
                };
                *mc_ptr = mc;
            } else {
                if (new_msgs) {
                    *msgs_ptr = new_msgs;
                }
                free(isolated);
                free(tc_id_dup);
            }

            csilk_json_free(tasks[t].args);
            free(tasks[t].tool_name);
            free(tasks[t].raw_arguments);
            free(tasks[t].result_str);
        }
        if (batch_mutated && seen_count) {
            *seen_count = 0;
        }
    }
}

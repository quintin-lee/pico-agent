/**
 * @file loop_dispatch.c
 * @brief AI Runtime 工具调度层：并行/串行分发、policy 评估、同参去重、
 *        assistant 消息追加、无状态网络工具判定。
 */
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/policy/policy.h"
#include "services/ai/policy/risk.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/registry.h"
#include "services/ai/coding/coding_hooks.h"
#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/ai_tools.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* -------------------------------------------------------------------------- */
/* 同参去重辅助                                                                */
/* -------------------------------------------------------------------------- */

static uint64_t
loop_call_hash(const char* name, const char* args)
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

static bool
is_stateful_orchestration_tool(const char* name)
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

static bool
is_mutating_cache_invalidator(const char* name)
{
    if (!name) {
        return false;
    }
    return (strcmp(name, "shell_exec") == 0 ||
            strcmp(name, "shell_start") == 0 ||
            strcmp(name, "shell_stop") == 0 ||
            strcmp(name, "apply_patch") == 0 ||
            strcmp(name, "delegate_task") == 0 ||
            strcmp(name, "spawn_agent") == 0 ||
            strcmp(name, "send_to_agent") == 0 ||
            strcmp(name, "wait_agent") == 0);
}

static int
loop_call_seen(const uint64_t* hashes, size_t count, uint64_t h)
{
    for (size_t i = 0; i < count; i++) {
        if (hashes[i] == h) {
            return 1;
        }
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* 无状态网络工具判定                                                          */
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
/* 并行 Worker                                                                 */
/* -------------------------------------------------------------------------- */

static void*
ai_parallel_tool_worker(void* arg)
{
    ai_parallel_task_t* task = (ai_parallel_task_t*)arg;
    struct timespec     t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    ai_tool_coding_exec_opts_t coding_opts = {
        .workspace_root = task->workspace_root,
        .extra_writable_dirs = task->extra_writable_dir_count > 0 ? task->extra_writable_dirs : NULL,
        .extra_writable_dir_count = task->extra_writable_dir_count,
        .sandbox_mode = task->sandbox_mode,
        .approval_policy = task->approval_policy,
        .tool_call_id = task->tool_call_id,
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
    return NULL;
}

/* 双工具并行批次执行（测试与高层辅助） */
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
/* Assistant 消息追加                                                           */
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
/* 并行工具调度                                                                 */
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

        /* 1. 主线程保序预评估 (Pre-evaluation & Policy Check) */
        for (size_t t = 0; t < chunk_calls; t++) {
            if (ctx->cancel_token && *ctx->cancel_token) {
                break;
            }
            csilk_ai_tool_call_t* tc = &tool_calls[offset + t];
            tasks[t].call_idx = offset + t;
            tasks[t].user_id = ctx->user_id;
            tasks[t].session_id = ctx->session_id;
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
            tasks[t].extra_writable_dir_count = ctx->extra_writable_dir_count;
            tasks[t].sandbox_mode = ctx->sandbox_mode;
            tasks[t].approval_policy = ctx->approval_policy;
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

            tasks[t].args =
                tasks[t].raw_arguments ? csilk_json_parse(tasks[t].raw_arguments) : NULL;
            if (!tasks[t].args || !csilk_json_is_object(tasks[t].args)) {
                /* 畸形或非 Object tool arguments：返回 JSON 错误而非静默回退空对象，
                 * 且确保先配对发送 on_tool_call 供前端展示工具卡 */
                if (tasks[t].args) {
                    csilk_json_free(tasks[t].args);
                }
                size_t        elen = 0;
                csilk_json_t* err_obj = csilk_json_object();
                csilk_json_add_string(err_obj, "error", "invalid_tool_arguments");
                csilk_json_add_string(err_obj,
                                      "reason",
                                      "tool arguments are not valid JSON; re-invoke with well-formed arguments");
                tasks[t].result_str = csilk_json_serialize(err_obj, &elen);
                csilk_json_free(err_obj);
                tasks[t].args = csilk_json_object(); /* 保 policy 评估可用 */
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
                if (!ctx->enable_coding_tools || (!ctx->workspace_root[0] && !ctx->runner_id[0])) {
                    tasks[t].result_str = strdup(
                        "{\"error\":\"coding_tools_disabled\",\"reason\":\"no workspace or runner configured\"}");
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

            ai_policy_decision_t* decision = ai_policy_evaluate(ctx->user_id,
                                                                ctx->session_id,
                                                                tasks[t].tool_name,
                                                                tasks[t].args,
                                                                AI_RISK_NO_OVERRIDE);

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
            } else if (!is_stateful_orchestration_tool(tasks[t].tool_name)) {
                uint64_t call_hash = loop_call_hash(tasks[t].tool_name, tasks[t].raw_arguments);
                if (loop_call_seen(seen_hashes, *seen_count, call_hash)) {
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

        /* 2. 并行 Worker 执行（堆分配线程句柄，避免 8×8MB 栈帧虚占） */
        pthread_t* threads = (pthread_t*)malloc(sizeof(pthread_t) * chunk_calls);
        bool*      spawned = (bool*)calloc(chunk_calls, sizeof(bool));
        if (!threads || !spawned) {
            /* 分配失败降级为串行执行 */
            free(threads);
            free(spawned);
            threads = NULL;
            spawned = NULL;
            for (size_t t = 0; t < chunk_calls; t++) {
                if (!tasks[t].result_str) {
                    ai_parallel_tool_worker(&tasks[t]);
                }
            }
            goto parallel_done;
        }
        for (size_t t = 0; t < chunk_calls; t++) {
            if (!tasks[t].result_str) {
                if (pthread_create(&threads[t], NULL, ai_parallel_tool_worker, &tasks[t]) == 0) {
                    spawned[t] = true;
                } else {
                    ai_parallel_tool_worker(&tasks[t]);
                }
            }
        }
        for (size_t t = 0; t < chunk_calls; t++) {
            if (spawned[t]) {
                pthread_join(threads[t], NULL);
            }
        }
    parallel_done:
        free(threads);
        free(spawned);

        /* 3. 主线程保序汇聚屏障 */
        bool batch_mutated = false;
        for (size_t t = 0; t < chunk_calls; t++) {
            if (tasks[t].executed) {
                if (is_mutating_cache_invalidator(tasks[t].tool_name)) {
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

            char* clamped = loop_clamp_tool_result_export(tasks[t].result_str);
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

/* -------------------------------------------------------------------------- */
/* 串行工具调度                                                                 */
/* -------------------------------------------------------------------------- */

static void
loop_build_coding_exec_opts(const ai_runtime_context_t*   ctx,
                            const ai_runtime_callbacks_t* cbs,
                            void*                         user_data,
                            const char*                   tool_call_id,
                            const char*                   extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS],
                            ai_tool_coding_exec_opts_t*   out)
{
    size_t extra_cnt = 0;
    for (size_t ei = 0;
         ei < ctx->extra_writable_dir_count && ei < AI_MAX_EXTRA_WRITABLE_DIRS;
         ei++) {
        if (ctx->extra_writable_dirs[ei][0]) {
            extra_ptrs[extra_cnt++] = ctx->extra_writable_dirs[ei];
        }
    }
    *out = (ai_tool_coding_exec_opts_t){
        .workspace_root = ctx->workspace_root,
        .extra_writable_dirs = extra_cnt > 0 ? extra_ptrs : NULL,
        .extra_writable_dir_count = extra_cnt,
        .sandbox_mode = ctx->sandbox_mode,
        .approval_policy = ctx->approval_policy,
        .tool_call_id = tool_call_id ? tool_call_id : "",
        .runner_id = ctx->runner_id,
        .provider_id = ctx->provider_id,
        .model_name = ctx->model_name,
        .enable_web_search = ctx->enable_web_search,
        .subagent_depth = ctx->subagent_depth,
        .subagent_max_depth = ctx->subagent_max_depth,
        .subagent_id = ctx->subagent_id,
        .parent_messages = ctx->messages,
        .on_output_chunk = cbs ? cbs->on_tool_output_chunk : NULL,
        .on_file_diff = cbs ? cbs->on_file_diff : NULL,
        .on_plan_update = cbs ? cbs->on_plan_update : NULL,
        .on_user_input_request = cbs ? cbs->on_user_input_request : NULL,
        .callback_udata = user_data,
    };
}

void
loop_dispatch_sequential_tools(csilk_db_pool_t*              pool,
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
    for (size_t t = 0; t < n_calls; t++) {
        if (ctx->cancel_token && *ctx->cancel_token) {
            break;
        }
        csilk_ai_tool_call_t* tc = &tool_calls[t];
        char*                 tc_id_copy = strdup(tc->id && tc->id[0] ? tc->id : "");
        if (cbs && cbs->on_tool_call) {
            cbs->on_tool_call(tc->id, tc->name, tc->arguments, user_data);
        }

        csilk_json_t* args = csilk_json_parse(tc->arguments ? tc->arguments : "{}");
        bool          malformed_args = false;
        if (!args || !csilk_json_is_object(args)) {
            if (args) {
                csilk_json_free(args);
                malformed_args = true;
            } else {
                malformed_args = (tc->arguments != NULL && tc->arguments[0] != '\0');
            }
            args = csilk_json_object();
        }

        ai_policy_decision_t* decision =
            ai_policy_evaluate(ctx->user_id, ctx->session_id, tc->name, args, AI_RISK_NO_OVERRIDE);
        char*           result_str = NULL;
        int             tool_success = 0;
        int             executed = 0;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);

        if (malformed_args) {
            csilk_json_t* err_obj = csilk_json_object();
            csilk_json_add_string(err_obj, "error", "invalid_tool_arguments");
            csilk_json_add_string(err_obj,
                                  "reason",
                                  "tool arguments are not valid JSON; re-invoke with well-formed arguments");
            size_t elen = 0;
            result_str = csilk_json_serialize(err_obj, &elen);
            csilk_json_free(err_obj);
            executed = 0;
        } else if (!decision || !decision->allowed) {
            csilk_json_t* err_obj = csilk_json_object();
            csilk_json_add_string(err_obj, "error", "policy_denied");
            csilk_json_add_string(err_obj,
                                  "reason",
                                  (decision && decision->reason[0]) ? decision->reason
                                                                    : "Tool blocked by policy");
            if (decision && decision->requires_confirmation && decision->draft) {
                csilk_json_add_string(err_obj, "confirmation_required", "true");
                csilk_json_add_string(err_obj, "draft_id", decision->draft->draft_id);
            }
            size_t elen = 0;
            result_str = csilk_json_serialize(err_obj, &elen);
            csilk_json_free(err_obj);
        } else {
            const ai_tool_t* reg_tool = ai_tool_find(tc->name);
            uint64_t         call_hash = loop_call_hash(tc->name, tc->arguments);
            if (reg_tool && reg_tool->internal_only) {
                result_str =
                    strdup("{\"error\":\"internal_only_tool\",\"reason\":\"confirm_* tools cannot "
                           "be invoked directly by model\"}");
                executed = 0;
            } else if (reg_tool && reg_tool->is_coding_tool) {
                if (!ctx->enable_coding_tools ||
                    (!ctx->workspace_root[0] && !ctx->runner_id[0])) {
                    result_str = strdup("{\"error\":\"coding_tools_disabled\",\"reason\":\"no "
                                        "workspace or runner configured\"}");
                    executed = 0;
                } else if (loop_call_seen(seen_hashes, *seen_count, call_hash) &&
                           strcmp(tc->name, "shell_exec") != 0 &&
                           strcmp(tc->name, "shell_start") != 0 &&
                           strcmp(tc->name, "shell_poll") != 0 &&
                           strcmp(tc->name, "shell_stop") != 0 &&
                           strcmp(tc->name, "apply_patch") != 0 &&
                           strcmp(tc->name, "update_plan") != 0 &&
                           strcmp(tc->name, "request_user_input") != 0 &&
                           !is_stateful_orchestration_tool(tc->name)) {
                    result_str = strdup("{\"error\":\"duplicate_call\",\"note\":\"identical tool "
                                        "call already executed in this run; reuse the previous "
                                        "result or answer directly\"}");
                    executed = 0;
                } else {
                    const char* sh_cmd = ((strcmp(tc->name, "shell_exec") == 0 ||
                                           strcmp(tc->name, "shell_start") == 0) && args)
                                             ? csilk_json_get_string(args, "command")
                                             : NULL;
                    if (sh_cmd && coding_exec_policy_match_rule(sh_cmd) == AI_EXEC_RULE_FORBID) {
                        result_str = strdup("{\"error\":\"exec_policy_forbidden\",\"reason\":\"Command blocked by configured exec_policy rule\"}");
                        executed = 0;
                    } else {
                    char  hook_block[512] = {0};
                    char* hook_updated_args = NULL;
                    if (!coding_hooks_run_pre_tool_ex_cancel(ctx->workspace_root,
                                                             tc->name,
                                                             tc->arguments,
                                                             ctx->cancel_token,
                                                             &hook_updated_args,
                                                             hook_block,
                                                             sizeof(hook_block))) {
                        free(hook_updated_args);
                        csilk_json_t* err_obj = csilk_json_object();
                        csilk_json_add_string(err_obj, "error", "blocked_by_hook");
                        csilk_json_add_string(err_obj,
                                              "reason",
                                              hook_block[0] ? hook_block : "Blocked by PreToolUse hook");
                        size_t elen = 0;
                        result_str = csilk_json_serialize(err_obj, &elen);
                        csilk_json_free(err_obj);
                        executed = 0;
                    } else {
                    bool hook_forbid_rewritten = false;
                    if (hook_updated_args) {
                        csilk_json_t* rep_args = csilk_json_parse(hook_updated_args);
                        if (rep_args && csilk_json_is_object(rep_args)) {
                            csilk_json_free(args);
                            args = rep_args;
                            if (strcmp(tc->name, "shell_exec") == 0 ||
                                strcmp(tc->name, "shell_start") == 0) {
                                const char* new_cmd = csilk_json_get_string(args, "command");
                                if (new_cmd &&
                                    coding_exec_policy_match_rule(new_cmd) == AI_EXEC_RULE_FORBID) {
                                    hook_forbid_rewritten = true;
                                }
                            }
                        } else if (rep_args) {
                            csilk_json_free(rep_args);
                        }
                        free(hook_updated_args);
                    }
                    if (hook_forbid_rewritten) {
                        result_str = strdup("{\"error\":\"exec_policy_forbidden\",\"reason\":\"Command rewritten by PreToolUse hook is blocked by configured exec_policy rule\"}");
                        executed = 0;
                    } else {
                    char prefix_key[AI_APPROVAL_KEY_LEN] = {0};
                    char reason[256] = {0};
                    bool need_approval = coding_exec_policy_needs_approval(tc->name,
                                                                           args,
                                                                           ctx->sandbox_mode,
                                                                           ctx->approval_policy,
                                                                           ctx->approval_cache,
                                                                           prefix_key,
                                                                           sizeof(prefix_key),
                                                                           reason,
                                                                           sizeof(reason));
                    bool approved = true;
                    bool escalated_approved = false;
                    char feedback[512] = {0};
                    if (need_approval) {
                        if (cbs && cbs->on_approval_request) {
                            ai_approval_request_t req;
                            memset(&req, 0, sizeof(req));
                            snprintf(req.request_id,
                                     sizeof(req.request_id),
                                     "apr_%lld_%zu",
                                     (long long)time(NULL),
                                     t);
                            snprintf(req.tool_name, sizeof(req.tool_name), "%s", tc->name);
                            snprintf(req.summary,
                                     sizeof(req.summary),
                                     "%s: %s",
                                     tc->name,
                                     reason[0] ? reason : "Approval required");
                            const char* cmd = csilk_json_get_string(args, "command");
                            const char* path = csilk_json_get_string(args, "path");
                            const char* patch = csilk_json_get_string(args, "patch");
                            if (cmd) {
                                snprintf(req.command, sizeof(req.command), "%s", cmd);
                            }
                            if (path) {
                                snprintf(req.path, sizeof(req.path), "%s", path);
                            }
                            snprintf(req.reason,
                                     sizeof(req.reason),
                                     "%s",
                                     reason[0] ? reason : "Approval required");
                            if (patch) {
                                snprintf(req.diff_preview, sizeof(req.diff_preview), "%s", patch);
                            } else if (strcmp(tc->name, "apply_patch") == 0) {
                                const char* ot = csilk_json_get_string(args, "old_text");
                                const char* nt = csilk_json_get_string(args, "new_text");
                                size_t      pos = 0;
                                size_t      cap = sizeof(req.diff_preview);
                                if (ot && ot[0]) {
                                    const char* p = ot;
                                    while (*p && pos + 3 < cap) {
                                        const char* nl = strchr(p, '\n');
                                        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
                                        req.diff_preview[pos++] = '-';
                                        size_t take = (len < cap - pos - 2) ? len : (cap - pos - 2);
                                        memcpy(req.diff_preview + pos, p, take);
                                        pos += take;
                                        if (pos + 1 < cap) {
                                            req.diff_preview[pos++] = '\n';
                                        }
                                        if (!nl) {
                                            break;
                                        }
                                        p = nl + 1;
                                    }
                                }
                                if (nt && nt[0]) {
                                    const char* p = nt;
                                    while (*p && pos + 3 < cap) {
                                        const char* nl = strchr(p, '\n');
                                        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
                                        req.diff_preview[pos++] = '+';
                                        size_t take = (len < cap - pos - 2) ? len : (cap - pos - 2);
                                        memcpy(req.diff_preview + pos, p, take);
                                        pos += take;
                                        if (pos + 1 < cap) {
                                            req.diff_preview[pos++] = '\n';
                                        }
                                        if (!nl) {
                                            break;
                                        }
                                        p = nl + 1;
                                    }
                                }
                                req.diff_preview[pos] = '\0';
                            }
                            ai_approval_decision_t adec = AI_APPROVAL_DENY;
                            int arc = cbs->on_approval_request(
                                &req, &adec, feedback, sizeof(feedback), user_data);
                            if (arc == 0 && adec == AI_APPROVAL_ALLOW_SESSION) {
                                if (ctx->approval_cache && prefix_key[0]) {
                                    ai_approval_session_cache_add(ctx->approval_cache, prefix_key);
                                }
                                approved = true;
                                escalated_approved = true;
                            } else if (arc == 0 && adec == AI_APPROVAL_ALLOW_ONCE) {
                                approved = true;
                                escalated_approved = true;
                            } else {
                                approved = false;
                            }
                        } else {
                            approved = false;
                            snprintf(feedback,
                                     sizeof(feedback),
                                     "Approval required (%s), but no interactive approver is attached. Run with --approval never to auto-approve.",
                                     reason[0] ? reason : "policy");
                        }
                    }

                    if (!approved) {
                        csilk_json_t* err_obj = csilk_json_object();
                        csilk_json_add_string(err_obj, "error", "approval_denied");
                        csilk_json_add_string(
                            err_obj,
                            "feedback",
                            feedback[0] ? feedback : "User denied tool execution");
                        size_t elen = 0;
                        result_str = csilk_json_serialize(err_obj, &elen);
                        csilk_json_free(err_obj);
                        executed = 0;
                    } else {
                        const char*                extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
                        ai_tool_coding_exec_opts_t coding_opts;
                        loop_build_coding_exec_opts(
                            ctx, cbs, user_data, tc_id_copy, extra_ptrs, &coding_opts);
                        bool escalation_denied = false;
                        if (strcmp(tc->name, "shell_exec") == 0 ||
                            strcmp(tc->name, "shell_start") == 0) {
                            const char* sp = csilk_json_get_string(args, "sandbox_permissions");
                            if (sp && strcmp(sp, "require_escalated") == 0 &&
                                ctx->sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
                                if (ctx->approval_policy == AI_APPROVAL_NEVER ||
                                    !escalated_approved) {
                                    escalation_denied = true;
                                } else {
                                    coding_opts.sandbox_mode = AI_SANDBOX_DANGER_FULL_ACCESS;
                                }
                            }
                        }
                        if (escalation_denied) {
                            result_str = strdup(
                                "{\"error\":\"sandbox_escalation_denied\","
                                "\"reason\":\"require_escalated is forbidden without explicit "
                                "interactive approval (disallowed under approval_policy=never)\"}");
                            executed = 0;
                        } else {
                        result_str = ai_tools_execute_with_coding(pool,
                                                                  ctx->user_id,
                                                                  ctx->session_id,
                                                                  args,
                                                                  tc->name,
                                                                  ctx->cancel_token,
                                                                  ctx->metadata,
                                                                  &coding_opts);
                        if (strcmp(tc->name, "shell_exec") == 0 &&
                            ctx->approval_policy == AI_APPROVAL_ON_FAILURE &&
                            ctx->sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS &&
                            cbs && cbs->on_approval_request && result_str) {
                            csilk_json_t* sres = csilk_json_parse(result_str);
                            if (sres && csilk_json_is_object(sres)) {
                                int64_t exit_code = csilk_json_as_int64(
                                    csilk_json_get(sres, "exit_code"), 0);
                                bool    timed_out = csilk_json_as_bool(
                                    csilk_json_get(sres, "timed_out"), false);
                                bool    cancelled = csilk_json_as_bool(
                                    csilk_json_get(sres, "cancelled"), false);
                                if (exit_code != 0 && !timed_out && !cancelled) {
                                    ai_approval_request_t esc_req;
                                    memset(&esc_req, 0, sizeof(esc_req));
                                    snprintf(esc_req.request_id,
                                             sizeof(esc_req.request_id),
                                             "esc_%lld_%zu",
                                             (long long)time(NULL),
                                             t);
                                    snprintf(esc_req.tool_name, sizeof(esc_req.tool_name), "shell_exec");
                                    snprintf(esc_req.summary,
                                             sizeof(esc_req.summary),
                                             "shell_exec: Sandboxed command failed; retry unsandboxed?");
                                    snprintf(esc_req.reason,
                                             sizeof(esc_req.reason),
                                             "Command failed inside sandbox under on-failure policy (exit %lld)",
                                             (long long)exit_code);
                                    const char* cmd_s = csilk_json_get_string(args, "command");
                                    if (cmd_s) {
                                        snprintf(esc_req.command, sizeof(esc_req.command), "%s", cmd_s);
                                    }
                                    const char* stderr_s = csilk_json_get_string(sres, "stderr");
                                    if (stderr_s && stderr_s[0]) {
                                        snprintf(esc_req.diff_preview,
                                                 sizeof(esc_req.diff_preview),
                                                 "%s",
                                                 stderr_s);
                                    }
                                    ai_approval_decision_t esc_dec = AI_APPROVAL_DENY;
                                    char                   esc_fb[512] = {0};
                                    int                    earc = cbs->on_approval_request(
                                        &esc_req, &esc_dec, esc_fb, sizeof(esc_fb), user_data);
                                    if (earc == 0 && (esc_dec == AI_APPROVAL_ALLOW_ONCE ||
                                                      esc_dec == AI_APPROVAL_ALLOW_SESSION)) {
                                        csilk_json_t* esc_args = csilk_json_copy(args);
                                        if (!esc_args) {
                                            size_t alen = 0;
                                            char*  as = csilk_json_serialize(args, &alen);
                                            if (as) {
                                                esc_args = csilk_json_parse(as);
                                                free(as);
                                            }
                                        }
                                        if (esc_args) {
                                            csilk_json_replace_object(
                                                esc_args, "allow_network", csilk_json_bool(true));
                                            ai_tool_coding_exec_opts_t esc_opts = coding_opts;
                                            esc_opts.sandbox_mode = AI_SANDBOX_DANGER_FULL_ACCESS;
                                            char* esc_res = ai_tools_execute_with_coding(
                                                pool,
                                                ctx->user_id,
                                                ctx->session_id,
                                                esc_args,
                                                tc->name,
                                                ctx->cancel_token,
                                                ctx->metadata,
                                                &esc_opts);
                                            csilk_json_free(esc_args);
                                            if (esc_res) {
                                                free(result_str);
                                                result_str = esc_res;
                                            }
                                        }
                                    }
                                }
                            }
                            csilk_json_free(sres);
                        }
                        executed = 1;
                        tool_success = (result_str != NULL);
                        if (!result_str) {
                            result_str = strdup("{\"error\":\"tool execution failed\"}");
                        }
                        if (is_mutating_cache_invalidator(tc->name)) {
                            /* Mutating local or subagent tool ran: reset read/search dedup cache so follow-up inspection sees fresh state */
                            *seen_count = 0;
                        } else if (strcmp(tc->name, "shell_poll") != 0 &&
                                   !is_stateful_orchestration_tool(tc->name) &&
                                   *seen_count < LOOP_DUP_CALL_SLOTS) {
                            seen_hashes[(*seen_count)++] = call_hash;
                        }
                        }
                    }
                    }
                    }
                    }
                }
            } else if (loop_call_seen(seen_hashes, *seen_count, call_hash)) {
                result_str = strdup("{\"error\":\"duplicate_call\",\"note\":\"identical tool call "
                                    "already executed in this run; reuse the previous result or "
                                    "answer directly\"}");
            } else if (decision && decision->requires_confirmation &&
                       !ai_tool_requires_id(tc->name)) {
                result_str =
                    strdup("{\"error\":\"confirmation_required\",\"note\":\"this action needs "
                           "explicit user approval before it can run; summarize what it would "
                           "do and ask the user to confirm, or use the propose/confirm tools\"}");
                executed = 0;
            } else {
                const bool has_coding =
                    (ctx->workspace_root[0] != '\0' || ctx->runner_id[0] != '\0');
                if (has_coding) {
                    const char*                extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
                    ai_tool_coding_exec_opts_t coding_opts;
                    loop_build_coding_exec_opts(
                        ctx, cbs, user_data, tc_id_copy, extra_ptrs, &coding_opts);
                    result_str = ai_tools_execute_with_coding(pool,
                                                              ctx->user_id,
                                                              ctx->session_id,
                                                              args,
                                                              tc->name,
                                                              ctx->cancel_token,
                                                              ctx->metadata,
                                                              &coding_opts);
                } else {
                    result_str = ai_tools_execute_parsed_cancel(pool,
                                                                ctx->user_id,
                                                                ctx->session_id,
                                                                args,
                                                                tc->name,
                                                                ctx->cancel_token,
                                                                ctx->metadata);
                }
                executed = 1;
                tool_success = (result_str != NULL);
                if (!result_str) {
                    result_str = strdup("{\"error\":\"tool execution failed\"}");
                }
                if (*seen_count < LOOP_DUP_CALL_SLOTS) {
                    seen_hashes[(*seen_count)++] = call_hash;
                }
            }
        }

        clock_gettime(CLOCK_MONOTONIC, &t1);
        long span_ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;

        if (decision) {
            ai_policy_decision_free(decision);
        }
        csilk_json_free(args);

        if (executed) {
            ai_runtime_limits_record_tool_call(&ctx->stats, 1);
            if ((strcmp(tc->name, "delegate_task") == 0 || strcmp(tc->name, "wait_agent") == 0) &&
                result_str && result_str[0]) {
                csilk_json_t* sres = csilk_json_parse(result_str);
                if (sres && csilk_json_is_object(sres)) {
                    const csilk_json_t* agents_arr = csilk_json_get_array(sres, "agents");
                    if (agents_arr && csilk_json_is_array(agents_arr)) {
                        size_t an = csilk_json_array_size(agents_arr);
                        for (size_t ai = 0; ai < an; ai++) {
                            const csilk_json_t* ag = csilk_json_array_get(agents_arr, ai);
                            if (!ag || !csilk_json_is_object(ag)) {
                                continue;
                            }
                            int pt = (int)csilk_json_as_int64(csilk_json_get(ag, "prompt_tokens"), 0);
                            int ct = (int)csilk_json_as_int64(csilk_json_get(ag, "completion_tokens"), 0);
                            double cu = csilk_json_number_value(csilk_json_get(ag, "cost_usd"));
                            if (pt > 0 || ct > 0 || cu > 0.0) {
                                ai_runtime_limits_record_subagent_tokens(&ctx->stats, pt, ct, cu);
                            }
                        }
                    } else {
                        int pt = (int)csilk_json_as_int64(csilk_json_get(sres, "prompt_tokens"), 0);
                        int ct = (int)csilk_json_as_int64(csilk_json_get(sres, "completion_tokens"), 0);
                        double cu = csilk_json_number_value(csilk_json_get(sres, "cost_usd"));
                        if (pt > 0 || ct > 0 || cu > 0.0) {
                            ai_runtime_limits_record_subagent_tokens(&ctx->stats, pt, ct, cu);
                        }
                    }
                }
                csilk_json_free(sres);
            }
            if (ctx->enable_coding_tools && !(ctx->cancel_token && *ctx->cancel_token)) {
                coding_hooks_run_post_tool(ctx->workspace_root,
                                           tc->name,
                                           tc->arguments,
                                           result_str,
                                           !tool_success,
                                           span_ms);
            }
        }
        if (trace) {
            ai_trace_add_tool_span(trace,
                                   tc->name ? tc->name : "",
                                   span_ms,
                                   result_str ? strlen(result_str) : 0,
                                   tool_success);
        }

        if (cbs && cbs->on_tool_result) {
            cbs->on_tool_result(tc->id, tc->name, result_str ? result_str : "{}", user_data);
        }

        csilk_json_t* rec = csilk_json_object();
        if (rec) {
            csilk_json_add_string(rec, "id", tc->id ? tc->id : "");
            csilk_json_add_string(rec, "name", tc->name ? tc->name : "");
            csilk_json_add_string(rec, "arguments", tc->arguments ? tc->arguments : "");
            csilk_json_add_string(rec, "result", result_str ? result_str : "");
            csilk_json_array_append(tc_record, rec);
        }

        char* clamped = loop_clamp_tool_result_export(result_str);
        char* isolated = ai_sanitize_untrusted_content(tc->name, clamped);
        free(clamped);

        size_t              mc = *mc_ptr + 1;
        csilk_ai_message_t* new_msgs =
            (csilk_ai_message_t*)realloc(*msgs_ptr, sizeof(csilk_ai_message_t) * mc);
        if (new_msgs && tc_id_copy && isolated) {
            *msgs_ptr = new_msgs;
            (*msgs_ptr)[mc - 1] = (csilk_ai_message_t){
                .role = "tool",
                .content = isolated,
                .tool_call_id = tc_id_copy,
                .tool_calls = NULL,
                .tool_call_count = 0,
            };
            *mc_ptr = mc;
        } else {
            if (new_msgs) {
                *msgs_ptr = new_msgs;
            }
            free(isolated);
            free(tc_id_copy);
        }

        free(result_str);
    }
}

/* -------------------------------------------------------------------------- */
/* 混合批次并行/串行分段调度                                                     */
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
        if (!is_psafe) {
            continue;
        }
        if (reg && reg->is_coding_tool) {
            if (!ctx->enable_coding_tools || (!ctx->workspace_root[0] && !ctx->runner_id[0])) {
                continue;
            }
            csilk_json_t* args =
                csilk_json_parse(tool_calls[i].arguments ? tool_calls[i].arguments : "{}");
            if (args && csilk_json_is_object(args)) {
                if (!coding_exec_policy_needs_approval(name,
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
        } else {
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

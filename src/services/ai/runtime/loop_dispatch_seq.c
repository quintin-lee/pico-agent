/**
 * @file loop_dispatch_seq.c
 * @brief AI Runtime serial tool dispatch: PreToolUse hook, exec_policy validation, approval confirmation and sandbox escalation retry.
 */
#include "services/ai/runtime/loop_dispatch_seq_priv.h"
#include "services/ai/coding/tools/coding_tools.h"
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
#include <stdlib.h>
#include <string.h>
#include <time.h>

static char*
serialize_error_json2(const char* k1, const char* v1, const char* k2, const char* v2)
{
    csilk_json_t* err_obj = csilk_json_object();
    csilk_json_add_string(err_obj, k1, v1);
    csilk_json_add_string(err_obj, k2, v2);
    size_t elen = 0;
    char*  out = csilk_json_serialize(err_obj, &elen);
    csilk_json_free(err_obj);
    return out;
}

static char*
execute_coding_tool_call(csilk_db_pool_t*              pool,
                         ai_runtime_context_t*         ctx,
                         const ai_runtime_callbacks_t* cbs,
                         void*                         user_data,
                         const csilk_ai_tool_call_t*   tc,
                         csilk_json_t**                args_ptr,
                         size_t                        call_index,
                         const char*                   tc_id_copy,
                         uint64_t                      call_hash,
                         uint64_t*                     seen_hashes,
                         size_t*                       seen_count,
                         int*                          out_executed,
                         int*                          out_success)
{
    csilk_json_t* args = *args_ptr;
    *out_executed = 0;
    *out_success = 0;

    if (ai_runtime_coding_tools_gate_blocked(ctx->enable_coding_tools,
                                             ctx->workspace_root,
                                             ctx->runner_id)) {
        return ai_runtime_coding_tools_gate_error_json();
    }
    if (loop_dispatch_call_seen(seen_hashes, *seen_count, call_hash) &&
        !coding_tool_is_shell_exec_family(tc->name) &&
        !coding_tool_is_shell_poll_family(tc->name) &&
        strcmp(tc->name, "shell_stop") != 0 &&
        strcmp(tc->name, "apply_patch") != 0 &&
        strcmp(tc->name, "update_plan") != 0 &&
        strcmp(tc->name, "request_user_input") != 0 &&
        !loop_dispatch_is_stateful_orchestration_tool(tc->name)) {
        return strdup("{\"error\":\"duplicate_call\",\"note\":\"identical tool "
                      "call already executed in this run; reuse the previous "
                      "result or answer directly\"}");
    }

    char exec_policy_reason[256] = {0};
    if (coding_exec_policy_tool_blocked(ctx->turn_execution_policy,
                                        tc->name,
                                        args,
                                        exec_policy_reason,
                                        sizeof(exec_policy_reason))) {
        return coding_exec_policy_blocked_json(exec_policy_reason);
    }

    if (coding_exec_policy_tool_is_forbidden(tc->name, args)) {
        return strdup("{\"error\":\"exec_policy_forbidden\",\"reason\":\"Command blocked by configured exec_policy rule\"}");
    }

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
        return serialize_error_json2(
            "error", "blocked_by_hook", "reason", hook_block[0] ? hook_block : "Blocked by PreToolUse hook");
    }

    bool hook_forbid_rewritten = false;
    bool hook_exec_blocked = false;
    if (hook_updated_args) {
        csilk_json_t* rep_args = csilk_json_parse(hook_updated_args);
        if (rep_args && csilk_json_is_object(rep_args)) {
            csilk_json_free(args);
            args = rep_args;
            *args_ptr = rep_args;
            if (coding_exec_policy_tool_is_forbidden(tc->name, args)) {
                hook_forbid_rewritten = true;
            } else if (coding_exec_policy_tool_blocked(ctx->turn_execution_policy,
                                                       tc->name,
                                                       args,
                                                       exec_policy_reason,
                                                       sizeof(exec_policy_reason))) {
                hook_exec_blocked = true;
            }
        } else if (rep_args) {
            csilk_json_free(rep_args);
        }
        free(hook_updated_args);
    }
    if (hook_exec_blocked) {
        return coding_exec_policy_blocked_json(exec_policy_reason);
    }
    if (hook_forbid_rewritten) {
        return strdup("{\"error\":\"exec_policy_forbidden\",\"reason\":\"Command rewritten by PreToolUse hook is blocked by configured exec_policy rule\"}");
    }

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
        approved = loop_dispatch_seq_priv_check_coding_approval(ctx,
                                                                cbs,
                                                                user_data,
                                                                tc,
                                                                args,
                                                                call_index,
                                                                reason,
                                                                prefix_key,
                                                                feedback,
                                                                sizeof(feedback),
                                                                &escalated_approved);
    }
    if (!approved) {
        return serialize_error_json2(
            "error", "approval_denied", "feedback", feedback[0] ? feedback : "User denied tool execution");
    }

    char* result_str = loop_dispatch_seq_priv_run_coding_tool(
        pool, ctx, cbs, user_data, tc, args, call_index, tc_id_copy, escalated_approved, out_executed);
    if (*out_executed) {
        *out_success = (result_str != NULL);
        if (!result_str) {
            result_str = strdup("{\"error\":\"tool execution failed\"}");
        }
        if (loop_dispatch_is_mutating_cache_invalidator(tc->name)) {
            /* Mutating local or subagent tool ran: reset read/search dedup cache so follow-up inspection sees fresh state */
            *seen_count = 0;
        } else if (strcmp(tc->name, "shell_poll") != 0 &&
                   !loop_dispatch_is_stateful_orchestration_tool(tc->name) &&
                   *seen_count < LOOP_DUP_CALL_SLOTS) {
            seen_hashes[(*seen_count)++] = call_hash;
        }
    }
    return result_str;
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

        csilk_json_t* args = ai_tool_args_parse_or_repair(tc->arguments, NULL);
        bool          malformed_args = (args == NULL && tc->arguments != NULL && tc->arguments[0] != '\0');
        if (!args) {
            args = csilk_json_object();
        }

        ai_policy_decision_t* decision = ai_policy_evaluate_ctx(
            ctx->user_id, ctx->session_id, tc->name, args, AI_RISK_NO_OVERRIDE, ctx->workspace_root,
            true);
        char*           result_str = NULL;
        int             tool_success = 0;
        int             executed = 0;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);

        if (malformed_args) {
            result_str = serialize_error_json2(
                "error",
                "invalid_tool_arguments",
                "reason",
                "tool arguments are not valid JSON; re-invoke with well-formed arguments");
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
            uint64_t         call_hash = loop_dispatch_call_hash(tc->name, tc->arguments);
            if (reg_tool && reg_tool->internal_only) {
                result_str =
                    strdup("{\"error\":\"internal_only_tool\",\"reason\":\"confirm_* tools cannot "
                           "be invoked directly by model\"}");
            } else if (reg_tool && reg_tool->is_coding_tool) {
                result_str = execute_coding_tool_call(pool,
                                                      ctx,
                                                      cbs,
                                                      user_data,
                                                      tc,
                                                      &args,
                                                      t,
                                                      tc_id_copy,
                                                      call_hash,
                                                      seen_hashes,
                                                      seen_count,
                                                      &executed,
                                                      &tool_success);
            } else if (loop_dispatch_call_seen(seen_hashes, *seen_count, call_hash)) {
                result_str = strdup("{\"error\":\"duplicate_call\",\"note\":\"identical tool call "
                                    "already executed in this run; reuse the previous result or "
                                    "answer directly\"}");
            } else if (decision && decision->requires_confirmation &&
                       !ai_tool_requires_id(tc->name)) {
                result_str =
                    strdup("{\"error\":\"confirmation_required\",\"note\":\"this action needs "
                           "explicit user approval before it can run; summarize what it would "
                           "do and ask the user to confirm, or use the propose/confirm tools\"}");
            } else {
                const bool has_coding =
                    (ctx->workspace_root[0] != '\0' || ctx->runner_id[0] != '\0');
                if (has_coding) {
                    const char*                extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
                    ai_tool_coding_exec_opts_t coding_opts;
                    loop_dispatch_seq_priv_build_coding_exec_opts(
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
            loop_dispatch_seq_priv_record_subagent_tokens(ctx, tc->name, result_str);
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

        char* clamped = loop_clamp_tool_result_for_tool(tc->name, result_str);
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

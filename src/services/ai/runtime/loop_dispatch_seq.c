/**
 * @file loop_dispatch_seq.c
 * @brief AI Runtime serial tool dispatch: PreToolUse hook, exec_policy validation, approval confirmation and sandbox escalation retry.
 */
#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/policy/policy.h"
#include "services/ai/policy/risk.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/registry.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/ai_tools.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
            uint64_t         call_hash = loop_dispatch_call_hash(tc->name, tc->arguments);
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
                } else if (loop_dispatch_call_seen(seen_hashes, *seen_count, call_hash) &&
                           !coding_tool_is_shell_exec_family(tc->name) &&
                           !coding_tool_is_shell_poll_family(tc->name) &&
                           strcmp(tc->name, "shell_stop") != 0 &&
                           strcmp(tc->name, "apply_patch") != 0 &&
                           strcmp(tc->name, "update_plan") != 0 &&
                           strcmp(tc->name, "request_user_input") != 0 &&
                           !loop_dispatch_is_stateful_orchestration_tool(tc->name)) {
                    result_str = strdup("{\"error\":\"duplicate_call\",\"note\":\"identical tool "
                                        "call already executed in this run; reuse the previous "
                                        "result or answer directly\"}");
                    executed = 0;
                } else {
                    const char* sh_cmd = NULL;
                    if (coding_tool_is_shell_exec_family(tc->name) && args) {
                        sh_cmd = csilk_json_get_string(args, "command");
                        if (!sh_cmd || !sh_cmd[0]) {
                            sh_cmd = csilk_json_get_string(args, "cmd");
                        }
                    }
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
                            if (coding_tool_is_shell_exec_family(tc->name)) {
                                const char* new_cmd = csilk_json_get_string(args, "command");
                                if (!new_cmd || !new_cmd[0]) {
                                    new_cmd = csilk_json_get_string(args, "cmd");
                                }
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
                        const char* pr_cmd = args ? csilk_json_get_string(args, "command") : NULL;
                        if ((!pr_cmd || !pr_cmd[0]) && args) {
                            pr_cmd = csilk_json_get_string(args, "cmd");
                        }
                        const char* pr_target = (pr_cmd && pr_cmd[0])
                                                    ? pr_cmd
                                                    : (args ? csilk_json_get_string(args, "path") : NULL);
                        char pr_reason[512] = {0};
                        coding_hook_perm_decision_t pr_dec = CODING_HOOK_PERM_UNDECIDED;
                        /* Security invariant: never let PermissionRequest override AI_EXEC_RULE_FORBID */
                        if (!(pr_cmd && coding_exec_policy_match_rule(pr_cmd) == AI_EXEC_RULE_FORBID)) {
                            pr_dec = coding_hooks_run_permission_request(
                                ctx->workspace_root,
                                tc->name,
                                pr_target,
                                tc->arguments,
                                pr_reason,
                                sizeof(pr_reason));
                        }
                        if (pr_dec == CODING_HOOK_PERM_ALLOW) {
                            approved = true;
                            escalated_approved = true;
                        } else if (pr_dec == CODING_HOOK_PERM_DENY) {
                            approved = false;
                            snprintf(feedback,
                                     sizeof(feedback),
                                     "%s",
                                     pr_reason[0] ? pr_reason : "Denied by PermissionRequest hook");
                        } else if (cbs && cbs->on_approval_request) {
                            coding_hooks_run_notification(ctx->workspace_root,
                                                          "",
                                                          "permission_prompt",
                                                          tc->name,
                                                          reason[0] ? reason : "Approval required");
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
                        if (coding_tool_is_shell_exec_family(tc->name)) {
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
                        if (coding_tool_is_shell_oneshot_family(tc->name) &&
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
                                    if (!cmd_s || !cmd_s[0]) {
                                        cmd_s = csilk_json_get_string(args, "cmd");
                                    }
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
                                    char                   esc_hrsn[256] = {0};
                                    coding_hook_perm_decision_t esc_hdec = CODING_HOOK_PERM_UNDECIDED;
                                    if (!(cmd_s && coding_exec_policy_match_rule(cmd_s) == AI_EXEC_RULE_FORBID)) {
                                        esc_hdec = coding_hooks_run_permission_request(
                                            ctx->workspace_root,
                                            tc->name,
                                            cmd_s,
                                            tc->arguments,
                                            esc_hrsn,
                                            sizeof(esc_hrsn));
                                    }
                                    int earc = -1;
                                    if (esc_hdec == CODING_HOOK_PERM_ALLOW) {
                                        earc = 0;
                                        esc_dec = AI_APPROVAL_ALLOW_ONCE;
                                    } else if (esc_hdec == CODING_HOOK_PERM_DENY) {
                                        earc = 0;
                                        esc_dec = AI_APPROVAL_DENY;
                                        snprintf(esc_fb, sizeof(esc_fb), "%s", esc_hrsn[0] ? esc_hrsn : "Denied by PermissionRequest hook");
                                    } else {
                                        coding_hooks_run_notification(ctx->workspace_root, "", "permission_prompt", tc->name, esc_req.reason);
                                        earc = cbs->on_approval_request(
                                            &esc_req, &esc_dec, esc_fb, sizeof(esc_fb), user_data);
                                    }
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
                        if (loop_dispatch_is_mutating_cache_invalidator(tc->name)) {
                            /* Mutating local or subagent tool ran: reset read/search dedup cache so follow-up inspection sees fresh state */
                            *seen_count = 0;
                        } else if (strcmp(tc->name, "shell_poll") != 0 &&
                                   !loop_dispatch_is_stateful_orchestration_tool(tc->name) &&
                                   *seen_count < LOOP_DUP_CALL_SLOTS) {
                            seen_hashes[(*seen_count)++] = call_hash;
                        }
                        }
                    }
                    }
                    }
                    }
                }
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
/* Mixed-batch parallel/serial segmented dispatch                                                     */
/* -------------------------------------------------------------------------- */


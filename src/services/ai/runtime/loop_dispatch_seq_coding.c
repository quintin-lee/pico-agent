/**
 * @file loop_dispatch_seq_coding.c
 * @brief Serial coding-tool helpers: coding exec option assembly, interactive/hook approval,
 *        sandbox escalation retry, and subagent token accounting.
 */
#include "services/ai/runtime/loop_dispatch_seq_priv.h"
#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void
loop_dispatch_seq_priv_build_coding_exec_opts(const ai_runtime_context_t*   ctx,
                                              const ai_runtime_callbacks_t* cbs,
                                              void*                         user_data,
                                              const char*                   tool_call_id,
                                              const char* extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS],
                                              ai_tool_coding_exec_opts_t* out)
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
        .execution_policy = ctx->turn_execution_policy,
        .tool_call_id = tool_call_id ? tool_call_id : "",
        .task_session_id = ctx->compact_session_id,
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

static size_t
append_diff_preview_lines(char* buf, size_t pos, size_t cap, char prefix, const char* text)
{
    if (!text || !text[0]) {
        return pos;
    }
    const char* p = text;
    while (*p && pos + 3 < cap) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        buf[pos++] = prefix;
        size_t take = (len < cap - pos - 2) ? len : (cap - pos - 2);
        memcpy(buf + pos, p, take);
        pos += take;
        if (pos + 1 < cap) {
            buf[pos++] = '\n';
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    return pos;
}

bool
loop_dispatch_seq_priv_check_coding_approval(ai_runtime_context_t*         ctx,
                                             const ai_runtime_callbacks_t* cbs,
                                             void*                         user_data,
                                             const csilk_ai_tool_call_t*   tc,
                                             const csilk_json_t*           args,
                                             size_t                        call_index,
                                             const char*                   reason,
                                             const char*                   prefix_key,
                                             char*                         feedback,
                                             size_t                        feedback_cap,
                                             bool*                         out_escalated_approved)
{
    *out_escalated_approved = false;
    const char* pr_cmd = args ? csilk_json_get_string(args, "command") : NULL;
    if ((!pr_cmd || !pr_cmd[0]) && args) {
        pr_cmd = csilk_json_get_string(args, "cmd");
    }
    const char* pr_target =
        (pr_cmd && pr_cmd[0]) ? pr_cmd : (args ? csilk_json_get_string(args, "path") : NULL);
    char                        pr_reason[512] = {0};
    coding_hook_perm_decision_t pr_dec = CODING_HOOK_PERM_UNDECIDED;
    /* Security invariant: never let PermissionRequest override AI_EXEC_RULE_FORBID */
    if (!coding_exec_policy_tool_is_forbidden(tc->name, args)) {
        pr_dec = coding_hooks_run_permission_request(
            ctx->workspace_root, tc->name, pr_target, tc->arguments, pr_reason, sizeof(pr_reason));
    }
    if (pr_dec == CODING_HOOK_PERM_ALLOW) {
        *out_escalated_approved = true;
        return true;
    }
    if (pr_dec == CODING_HOOK_PERM_DENY) {
        snprintf(feedback,
                 feedback_cap,
                 "%s",
                 pr_reason[0] ? pr_reason : "Denied by PermissionRequest hook");
        return false;
    }
    if (cbs && cbs->on_approval_request) {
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
                 call_index);
        snprintf(req.tool_name, sizeof(req.tool_name), "%s", tc->name);
        snprintf(req.summary,
                 sizeof(req.summary),
                 "%s: %s",
                 tc->name,
                 reason[0] ? reason : "Approval required");
        const char* cmd = csilk_json_get_string(args, "command");
        if (!cmd || !cmd[0]) {
            cmd = csilk_json_get_string(args, "cmd");
        }
        const char* path = csilk_json_get_string(args, "path");
        const char* patch = csilk_json_get_string(args, "patch");
        if (cmd) {
            snprintf(req.command, sizeof(req.command), "%s", cmd);
        }
        if (path) {
            snprintf(req.path, sizeof(req.path), "%s", path);
        }
        snprintf(req.reason, sizeof(req.reason), "%s", reason[0] ? reason : "Approval required");
        if (patch) {
            snprintf(req.diff_preview, sizeof(req.diff_preview), "%s", patch);
        } else if (strcmp(tc->name, "apply_patch") == 0) {
            const char* ot = csilk_json_get_string(args, "old_text");
            const char* nt = csilk_json_get_string(args, "new_text");
            size_t      pos = 0;
            pos = append_diff_preview_lines(
                req.diff_preview, pos, sizeof(req.diff_preview), '-', ot);
            pos = append_diff_preview_lines(
                req.diff_preview, pos, sizeof(req.diff_preview), '+', nt);
            req.diff_preview[pos] = '\0';
        }
        ai_approval_decision_t adec = AI_APPROVAL_DENY;
        int                    arc =
            cbs->on_approval_request(&req, &adec, feedback, feedback_cap, user_data);
        if (arc == 0 && adec == AI_APPROVAL_ALLOW_SESSION) {
            if (ctx->approval_cache && prefix_key[0]) {
                ai_approval_session_cache_add(ctx->approval_cache, prefix_key);
            }
            *out_escalated_approved = true;
            return true;
        }
        if (arc == 0 && adec == AI_APPROVAL_ALLOW_ONCE) {
            *out_escalated_approved = true;
            return true;
        }
        return false;
    }

    snprintf(feedback,
             feedback_cap,
             "Approval required (%s), but no interactive approver is attached. Run with --approval never to auto-approve.",
             reason[0] ? reason : "policy");
    return false;
}

static char*
retry_on_failure_escalated(csilk_db_pool_t*                  pool,
                           ai_runtime_context_t*             ctx,
                           const ai_runtime_callbacks_t*     cbs,
                           void*                             user_data,
                           const csilk_ai_tool_call_t*       tc,
                           const csilk_json_t*               args,
                           size_t                            call_index,
                           const ai_tool_coding_exec_opts_t* coding_opts,
                           const char*                       result_str)
{
    csilk_json_t* sres = csilk_json_parse(result_str);
    if (!sres || !csilk_json_is_object(sres)) {
        csilk_json_free(sres);
        return NULL;
    }
    int64_t exit_code = csilk_json_as_int64(csilk_json_get(sres, "exit_code"), 0);
    bool    timed_out = csilk_json_as_bool(csilk_json_get(sres, "timed_out"), false);
    bool    cancelled = csilk_json_as_bool(csilk_json_get(sres, "cancelled"), false);
    char*   esc_res = NULL;
    if (exit_code != 0 && !timed_out && !cancelled) {
        ai_approval_request_t esc_req;
        memset(&esc_req, 0, sizeof(esc_req));
        snprintf(esc_req.request_id,
                 sizeof(esc_req.request_id),
                 "esc_%lld_%zu",
                 (long long)time(NULL),
                 call_index);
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
            snprintf(esc_req.diff_preview, sizeof(esc_req.diff_preview), "%s", stderr_s);
        }
        ai_approval_decision_t      esc_dec = AI_APPROVAL_DENY;
        char                        esc_fb[512] = {0};
        char                        esc_hrsn[256] = {0};
        coding_hook_perm_decision_t esc_hdec = CODING_HOOK_PERM_UNDECIDED;
        if (!(cmd_s && coding_exec_policy_match_rule(cmd_s) == AI_EXEC_RULE_FORBID)) {
            esc_hdec = coding_hooks_run_permission_request(
                ctx->workspace_root, tc->name, cmd_s, tc->arguments, esc_hrsn, sizeof(esc_hrsn));
        }
        int earc = -1;
        if (esc_hdec == CODING_HOOK_PERM_ALLOW) {
            earc = 0;
            esc_dec = AI_APPROVAL_ALLOW_ONCE;
        } else if (esc_hdec == CODING_HOOK_PERM_DENY) {
            earc = 0;
            esc_dec = AI_APPROVAL_DENY;
            snprintf(esc_fb,
                     sizeof(esc_fb),
                     "%s",
                     esc_hrsn[0] ? esc_hrsn : "Denied by PermissionRequest hook");
        } else {
            coding_hooks_run_notification(
                ctx->workspace_root, "", "permission_prompt", tc->name, esc_req.reason);
            earc = cbs->on_approval_request(&esc_req, &esc_dec, esc_fb, sizeof(esc_fb), user_data);
        }
        if (earc == 0 &&
            (esc_dec == AI_APPROVAL_ALLOW_ONCE || esc_dec == AI_APPROVAL_ALLOW_SESSION)) {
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
                csilk_json_replace_object(esc_args, "allow_network", csilk_json_bool(true));
                ai_tool_coding_exec_opts_t esc_opts = *coding_opts;
                esc_opts.sandbox_mode = AI_SANDBOX_DANGER_FULL_ACCESS;
                esc_res = ai_tools_execute_with_coding(pool,
                                                       ctx->user_id,
                                                       ctx->session_id,
                                                       esc_args,
                                                       tc->name,
                                                       ctx->cancel_token,
                                                       ctx->metadata,
                                                       &esc_opts);
                csilk_json_free(esc_args);
            }
        }
    }
    csilk_json_free(sres);
    return esc_res;
}

char*
loop_dispatch_seq_priv_run_coding_tool(csilk_db_pool_t*              pool,
                                       ai_runtime_context_t*         ctx,
                                       const ai_runtime_callbacks_t* cbs,
                                       void*                         user_data,
                                       const csilk_ai_tool_call_t*   tc,
                                       csilk_json_t*                 args,
                                       size_t                        call_index,
                                       const char*                   tc_id_copy,
                                       bool                          escalated_approved,
                                       int*                          out_executed)
{
    const char*                extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
    ai_tool_coding_exec_opts_t coding_opts;
    loop_dispatch_seq_priv_build_coding_exec_opts(
        ctx, cbs, user_data, tc_id_copy, extra_ptrs, &coding_opts);
    if (coding_tool_is_shell_exec_family(tc->name)) {
        const char* sp = csilk_json_get_string(args, "sandbox_permissions");
        if (sp && strcmp(sp, "require_escalated") == 0 &&
            ctx->sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
            if (ctx->approval_policy == AI_APPROVAL_NEVER || !escalated_approved) {
                *out_executed = 0;
                return strdup(
                    "{\"error\":\"sandbox_escalation_denied\","
                    "\"reason\":\"require_escalated is forbidden without explicit "
                    "interactive approval (disallowed under approval_policy=never)\"}");
            }
            coding_opts.sandbox_mode = AI_SANDBOX_DANGER_FULL_ACCESS;
        }
    }
    char* result_str = ai_tools_execute_with_coding(pool,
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
        char* esc_res = retry_on_failure_escalated(
            pool, ctx, cbs, user_data, tc, args, call_index, &coding_opts, result_str);
        if (esc_res) {
            free(result_str);
            result_str = esc_res;
        }
    }
    *out_executed = 1;
    return result_str;
}

void
loop_dispatch_seq_priv_record_subagent_tokens(ai_runtime_context_t* ctx,
                                              const char*           tool_name,
                                              const char*           result_str)
{
    if ((strcmp(tool_name, "delegate_task") != 0 && strcmp(tool_name, "wait_agent") != 0) ||
        !result_str || !result_str[0]) {
        return;
    }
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
                int    pt = (int)csilk_json_as_int64(csilk_json_get(ag, "prompt_tokens"), 0);
                int    ct = (int)csilk_json_as_int64(csilk_json_get(ag, "completion_tokens"), 0);
                double cu = csilk_json_number_value(csilk_json_get(ag, "cost_usd"));
                if (pt > 0 || ct > 0 || cu > 0.0) {
                    ai_runtime_limits_record_subagent_tokens(&ctx->stats, pt, ct, cu);
                }
            }
        } else {
            int    pt = (int)csilk_json_as_int64(csilk_json_get(sres, "prompt_tokens"), 0);
            int    ct = (int)csilk_json_as_int64(csilk_json_get(sres, "completion_tokens"), 0);
            double cu = csilk_json_number_value(csilk_json_get(sres, "cost_usd"));
            if (pt > 0 || ct > 0 || cu > 0.0) {
                ai_runtime_limits_record_subagent_tokens(&ctx->stats, pt, ct, cu);
            }
        }
    }
    csilk_json_free(sres);
}

#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/sandbox/coding_sandbox_exec_policy.h"
#include "services/ai/coding/tools/coding_tools.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void
extract_command_prefix(const char* command, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!command) {
        return;
    }
    while (*command && isspace((unsigned char)*command)) {
        command++;
    }
    size_t pos = 0;
    int    tokens = 0;
    const char* p = command;
    while (*p && tokens < 2 && pos + 2 < cap) {
        if (*p == '|' || *p == '&' || *p == ';') {
            break;
        }
        if (isspace((unsigned char)*p)) {
            if (tokens == 1) {
                break;
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (!*p || *p == '|' || *p == '&' || *p == ';') {
                break;
            }
            if (pos > 0 && pos + 1 < cap) {
                out[pos++] = ' ';
            }
            tokens++;
            continue;
        }
        out[pos++] = *p++;
    }
    out[pos] = '\0';
}

static bool
has_redirection_or_subshell(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    return strpbrk(command, "><`\n") != NULL || strstr(command, "$(") != NULL;
}

void
coding_exec_policy_evaluate(const char*                  tool_name,
                            const csilk_json_t*          args,
                            ai_sandbox_mode_t            sandbox_mode,
                            ai_approval_policy_t         policy,
                            ai_approval_session_cache_t* cache,
                            coding_exec_policy_eval_t*   out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!tool_name || !tool_name[0]) {
        return;
    }

    if (strcmp(tool_name, "read_file") == 0 || strcmp(tool_name, "list_dir") == 0 ||
        strcmp(tool_name, "search_files") == 0 || strcmp(tool_name, "find_files") == 0 ||
        strcmp(tool_name, "file_outline") == 0 ||
        strcmp(tool_name, "lsp_query") == 0 ||
        strcmp(tool_name, "update_plan") == 0 ||
        coding_tool_is_shell_poll_family(tool_name) ||
        strcmp(tool_name, "shell_stop") == 0 || strcmp(tool_name, "view_image") == 0 ||
        strcmp(tool_name, "delegate_task") == 0 ||
        strcmp(tool_name, "spawn_agent") == 0 ||
        strcmp(tool_name, "send_to_agent") == 0 ||
        strcmp(tool_name, "send_input") == 0 ||
        strcmp(tool_name, "wait_agent") == 0 ||
        strcmp(tool_name, "wait") == 0 ||
        strcmp(tool_name, "resume_agent") == 0 ||
        strcmp(tool_name, "spawn_agents_on_csv") == 0 ||
        strcmp(tool_name, "list_agents") == 0 ||
        strcmp(tool_name, "close_agent") == 0 ||
        strcmp(tool_name, "request_user_input") == 0 ||
        strcmp(tool_name, "list_memories") == 0 ||
        strcmp(tool_name, "list_mcp_resources") == 0 ||
        strcmp(tool_name, "list_mcp_resource_templates") == 0 ||
        strcmp(tool_name, "read_mcp_resource") == 0) {
        out->is_safe_readonly = true;
        return;
    }

    if (strcmp(tool_name, "apply_patch") == 0) {
        const char* verify_cmd = args ? csilk_json_get_string(args, "verify") : NULL;
        snprintf(out->prefix_key, sizeof(out->prefix_key), "apply_patch");
        if (sandbox_mode == AI_SANDBOX_READ_ONLY) {
            return; /* tool itself returns explicit read-only sandbox error */
        }
        if (verify_cmd && verify_cmd[0]) {
            csilk_json_t* v_args = csilk_json_object();
            csilk_json_add_string(v_args, "command", verify_cmd);
            coding_exec_policy_eval_t v_ev;
            coding_exec_policy_evaluate(
                "shell_exec", v_args, sandbox_mode, policy, cache, &v_ev);
            csilk_json_free(v_args);
            if (v_ev.matched_rule == AI_EXEC_RULE_FORBID) {
                out->matched_rule = AI_EXEC_RULE_FORBID;
                out->needs_approval = true;
                out->is_dangerous = v_ev.is_dangerous;
                out->prefix_key[0] = '\0';
                snprintf(out->reason,
                         sizeof(out->reason),
                         "%s",
                         v_ev.reason[0] ? v_ev.reason
                                        : "apply_patch verify command forbidden by exec_policy");
                return;
            }
            if (v_ev.needs_approval || v_ev.is_dangerous) {
                out->needs_approval = true;
                out->is_dangerous = v_ev.is_dangerous;
                out->prefix_key[0] = '\0';
                snprintf(out->reason,
                         sizeof(out->reason),
                         "apply_patch with verify command: %.180s",
                         v_ev.reason[0] ? v_ev.reason : verify_cmd);
                return;
            }
        }
        if (policy == AI_APPROVAL_NEVER || policy == AI_APPROVAL_ON_FAILURE) {
            return;
        }
        if (cache && ai_approval_session_cache_contains(cache, "apply_patch")) {
            return;
        }
        out->needs_approval = true;
        snprintf(out->reason, sizeof(out->reason), "Modify workspace file via apply_patch");
        return;
    }

    if (strcmp(tool_name, "run_checks") == 0) {
        const csilk_json_t* cmds = args ? csilk_json_get_array(args, "commands") : NULL;
        const csilk_json_t* batch_an = args ? csilk_json_get(args, "allow_network") : NULL;
        const char*         batch_just = args ? csilk_json_get_string(args, "justification") : NULL;
        if (!cmds || !csilk_json_is_array(cmds) || csilk_json_array_size(cmds) == 0) {
            out->is_safe_readonly = false;
            out->needs_approval = (policy != AI_APPROVAL_NEVER);
            snprintf(out->reason, sizeof(out->reason), "Execute batch checks via run_checks");
            return;
        }
        size_t n = csilk_json_array_size(cmds);
        bool   all_safe = true;
        bool   any_danger = false;
        bool   any_approval = false;
        char   first_reason[256] = {0};
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* entry = csilk_json_array_get(cmds, i);
            const char*         cmd = (entry && csilk_json_is_object(entry))
                                          ? csilk_json_get_string(entry, "command")
                                          : NULL;
            if (!cmd || !cmd[0]) {
                continue;
            }
            csilk_json_t* sub_args = csilk_json_object();
            csilk_json_add_string(sub_args, "command", cmd);
            if (batch_an) {
                csilk_json_add_bool(sub_args, "allow_network", csilk_json_as_bool(batch_an, false));
            }
            if (batch_just && batch_just[0]) {
                csilk_json_add_string(sub_args, "justification", batch_just);
            }
            coding_exec_policy_eval_t sub_ev;
            coding_exec_policy_evaluate(
                "shell_exec", sub_args, sandbox_mode, policy, cache, &sub_ev);
            csilk_json_free(sub_args);
            if (sub_ev.matched_rule == AI_EXEC_RULE_FORBID) {
                out->matched_rule = AI_EXEC_RULE_FORBID;
                out->needs_approval = true;
                out->is_dangerous = sub_ev.is_dangerous;
                out->is_safe_readonly = false;
                out->prefix_key[0] = '\0';
                snprintf(out->reason,
                         sizeof(out->reason),
                         "%s",
                         sub_ev.reason[0] ? sub_ev.reason
                                          : "Command in run_checks forbidden by exec_policy");
                return;
            }
            if (!sub_ev.is_safe_readonly) {
                all_safe = false;
            }
            if (sub_ev.is_dangerous) {
                any_danger = true;
            }
            if (sub_ev.needs_approval) {
                any_approval = true;
                if (!first_reason[0] && sub_ev.reason[0]) {
                    snprintf(first_reason, sizeof(first_reason), "%s", sub_ev.reason);
                }
            }
        }
        out->prefix_key[0] = '\0';
        out->is_safe_readonly = all_safe;
        out->is_dangerous = any_danger;
        out->needs_approval = any_approval;
        if (any_approval) {
            snprintf(out->reason,
                     sizeof(out->reason),
                     "%s",
                     first_reason[0] ? first_reason : "Execute batch checks via run_checks");
        }
        return;
    }

    if (coding_tool_is_shell_exec_family(tool_name)) {
        const char* cmd = args ? csilk_json_get_string(args, "command") : NULL;
        if ((!cmd || !cmd[0]) && args) {
            cmd = csilk_json_get_string(args, "cmd");
        }
        const char* sp = args ? csilk_json_get_string(args, "sandbox_permissions") : NULL;
        const char* arg_just = args ? csilk_json_get_string(args, "justification") : NULL;
        bool        req_escalated = (sp && strcmp(sp, "require_escalated") == 0);
        bool        allow_net = args ? (csilk_json_get_bool(args, "allow_network") != 0) : false;
        bool        chained = coding_sandbox_exec_command_has_shell_chaining(cmd);
        bool        has_redir = has_redirection_or_subshell(cmd);
        char        prefix[96] = {0};
        out->is_chained = chained;
        if (!chained && !req_escalated) {
            extract_command_prefix(cmd, prefix, sizeof(prefix));
            snprintf(out->prefix_key, sizeof(out->prefix_key), "shell:%s", prefix[0] ? prefix : "cmd");
        }

        ai_exec_rule_action_t ract =
            coding_exec_policy_match_rule_ex(cmd, out->justification, sizeof(out->justification));
        if (arg_just && arg_just[0] && !out->justification[0]) {
            snprintf(out->justification, sizeof(out->justification), "%s", arg_just);
        }
        out->matched_rule = ract;
        out->is_dangerous = allow_net || req_escalated || coding_sandbox_exec_is_dangerous_command(cmd);
        out->is_safe_readonly = coding_sandbox_exec_is_safe_readonly_command(cmd);

        if (ract == AI_EXEC_RULE_FORBID) {
            out->needs_approval = true;
            snprintf(out->reason,
                     sizeof(out->reason),
                     "%s",
                     out->justification[0] ? out->justification
                                           : "Command forbidden by exec_policy rule");
            return;
        }

        if (policy == AI_APPROVAL_NEVER) {
            if (req_escalated && sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
                out->prefix_key[0] = '\0';
                snprintf(out->reason,
                         sizeof(out->reason),
                         "require_escalated is forbidden under approval_policy=never");
            }
            return;
        }

        if (req_escalated) {
            out->prefix_key[0] = '\0';
            out->needs_approval = true;
            snprintf(out->reason,
                     sizeof(out->reason),
                     "%s",
                     (arg_just && arg_just[0])
                         ? arg_just
                         : "Shell command requests escalated unsandboxed execution");
            return;
        }

        if (ract == AI_EXEC_RULE_PROMPT) {
            out->needs_approval = true;
            snprintf(out->reason,
                     sizeof(out->reason),
                     "%s",
                     out->justification[0] ? out->justification
                                           : "Approval required by exec_policy rule");
            return;
        }

        if (out->is_dangerous) {
            out->needs_approval = true;
            const char* base = allow_net ? "Shell command requests network access"
                                         : "Potentially destructive or networked shell command";
            if (arg_just && arg_just[0]) {
                snprintf(out->reason, sizeof(out->reason), "%s (%s)", base, arg_just);
            } else {
                snprintf(out->reason, sizeof(out->reason), "%s", base);
            }
            return;
        }

        if (ract == AI_EXEC_RULE_ALLOW && !has_redir && !chained) {
            return;
        }

        if (out->is_safe_readonly && policy != AI_APPROVAL_UNTRUSTED) {
            return;
        }

        if (policy == AI_APPROVAL_ON_FAILURE) {
            return;
        }

        if (!chained && cache && out->prefix_key[0] &&
            ai_approval_session_cache_contains(cache, out->prefix_key)) {
            return;
        }

        out->needs_approval = true;
        const char* base = out->is_safe_readonly ? "Untrusted approval policy requires confirmation"
                                                 : "Execute mutating shell command";
        if (arg_just && arg_just[0]) {
            snprintf(out->reason, sizeof(out->reason), "%s (%s)", base, arg_just);
        } else {
            snprintf(out->reason, sizeof(out->reason), "%s", base);
        }
    }
}

bool
coding_exec_policy_needs_approval(const char*                  tool_name,
                                  const csilk_json_t*          args,
                                  ai_sandbox_mode_t            sandbox_mode,
                                  ai_approval_policy_t         policy,
                                  ai_approval_session_cache_t* cache,
                                  char*                        out_prefix_key,
                                  size_t                       key_cap,
                                  char*                        out_reason,
                                  size_t                       reason_cap)
{
    coding_exec_policy_eval_t ev;
    coding_exec_policy_evaluate(tool_name, args, sandbox_mode, policy, cache, &ev);
    if (out_prefix_key && key_cap > 0) {
        snprintf(out_prefix_key, key_cap, "%s", ev.prefix_key);
    }
    if (out_reason && reason_cap > 0) {
        snprintf(out_reason, reason_cap, "%s", ev.reason);
    }
    return ev.needs_approval;
}

bool
coding_exec_policy_shell_parallel_eligible(const csilk_json_t* args)
{
    if (!args || !csilk_json_is_object(args)) {
        return false;
    }
    if (csilk_json_as_bool(csilk_json_get(args, "allow_network"), false)) {
        return false;
    }
    const char* sp = csilk_json_get_string(args, "sandbox_permissions");
    if (sp && strcmp(sp, "require_escalated") == 0) {
        return false;
    }
    if (csilk_json_as_bool(csilk_json_get(args, "login"), false)) {
        return false;
    }
    const char* cmd = csilk_json_get_string(args, "command");
    if ((!cmd || !cmd[0]) && args) {
        cmd = csilk_json_get_string(args, "cmd");
    }
    if (!cmd || !cmd[0]) {
        return false;
    }
    if (coding_sandbox_exec_is_dangerous_command(cmd)) {
        return false;
    }
    ai_exec_rule_action_t ract = coding_exec_policy_match_rule(cmd);
    if (ract == AI_EXEC_RULE_FORBID || ract == AI_EXEC_RULE_PROMPT) {
        return false;
    }
    /* Reuse the same read-only classifier the approval gate uses; anything it rejects
     * (chaining, redirection, mutation, dangerous tokens) stays serial. */
    return coding_sandbox_exec_is_safe_readonly_command(cmd);
}

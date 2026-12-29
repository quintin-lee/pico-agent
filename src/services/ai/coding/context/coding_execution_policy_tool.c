#include "services/ai/coding/context/coding_execution_policy.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
set_block_reason(char* reason, size_t reason_cap)
{
    if (reason && reason_cap > 0) {
        snprintf(reason,
                 reason_cap,
                 "Blocked by the current user's execution restriction for this turn.");
    }
}

bool
coding_exec_policy_tool_blocked(unsigned             policy,
                                const char*          tool_name,
                                const csilk_json_t*  args,
                                char*                reason,
                                size_t               reason_cap)
{
    if (policy == 0 || !tool_name || !tool_name[0]) {
        return false;
    }
    bool shell_exec = strcmp(tool_name, "shell_exec") == 0 ||
                      strcmp(tool_name, "shell_command") == 0 ||
                      strcmp(tool_name, "exec_command") == 0 ||
                      strcmp(tool_name, "shell_start") == 0;
    if (shell_exec) {
        const char* cmd = args ? csilk_json_get_string(args, "command") : NULL;
        if (!cmd || !cmd[0]) {
            cmd = args ? csilk_json_get_string(args, "cmd") : NULL;
        }
        if (coding_exec_policy_command_blocked(policy, cmd)) {
            set_block_reason(reason, reason_cap);
            return true;
        }
        return false;
    }
    bool shell_poll = strcmp(tool_name, "shell_poll") == 0 ||
                      strcmp(tool_name, "write_stdin") == 0;
    if (shell_poll) {
        if (policy & CODING_EXEC_POLICY_NO_SHELL) {
            set_block_reason(reason, reason_cap);
            return true;
        }
        return false;
    }
    if (strcmp(tool_name, "run_checks") == 0) {
        if (policy & CODING_EXEC_POLICY_NO_SHELL) {
            set_block_reason(reason, reason_cap);
            return true;
        }
        const csilk_json_t* cmds = args ? csilk_json_get_array(args, "commands") : NULL;
        if (!cmds || !csilk_json_is_array(cmds)) {
            return false;
        }
        size_t n = csilk_json_array_size(cmds);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* item = csilk_json_array_get(cmds, i);
            if (!item || !csilk_json_is_object(item)) {
                continue;
            }
            const char* cmd = csilk_json_get_string(item, "command");
            if (cmd && coding_exec_policy_command_blocked(policy, cmd)) {
                set_block_reason(reason, reason_cap);
                return true;
            }
        }
        return false;
    }
    return false;
}

char*
coding_exec_policy_blocked_json(const char* reason)
{
    csilk_json_t* obj = csilk_json_object();
    if (!obj) {
        return strdup("{\"error\":\"execution_policy_blocked\"}");
    }
    csilk_json_add_string(obj, "error", "execution_policy_blocked");
    csilk_json_add_string(obj,
                          "reason",
                          (reason && reason[0])
                              ? reason
                              : "Blocked by the current user's execution restriction for this turn.");
    size_t len = 0;
    char*  out = csilk_json_serialize(obj, &len);
    csilk_json_free(obj);
    return out ? out : strdup("{\"error\":\"execution_policy_blocked\"}");
}

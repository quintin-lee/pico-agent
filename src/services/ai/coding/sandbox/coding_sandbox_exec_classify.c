#include "services/ai/coding/sandbox/coding_sandbox_exec_policy_priv.h"

#include <ctype.h>
#include <string.h>
#include <strings.h>

static bool
cmd_contains_flag_token(const char* cmd, const char* flag)
{
    if (!cmd || !flag || !flag[0]) {
        return false;
    }
    size_t      flen = strlen(flag);
    const char* p = cmd;
    while ((p = strstr(p, flag)) != NULL) {
        bool left_ok = (p == cmd || isspace((unsigned char)p[-1]));
        bool right_ok = (p[flen] == '\0' || isspace((unsigned char)p[flen]) || p[flen] == '=');
        if (left_ok && right_ok) {
            return true;
        }
        p += flen;
    }
    return false;
}

static bool
is_dangerous_command_text(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    static const char* const k_danger[] = {
        "rm -rf",       "rm -fr",      "rm -r ",     "rm -f -r",
        "rm --recursive","rm --force",
        "sudo ",        "su ",         "doas ",      "chmod 777",
        "chmod 0777",   "chmod -R",    "chown ",     "git push",
        "git reset --hard","git checkout -- .","git filter-branch",
        "git clean -f", "git clean -d","curl ",      "wget ",
        "nc ",          "ncat ",       "socat ",     "telnet ",
        "ssh ",         "scp ",        "rsync ",     "dd ",
        "shred ",       "mkfs",        "fdisk",      "parted",
        "mount ",       "umount ",     "docker run", "podman run",
        "kill -9",      "pkill ",      "killall ",
        "npm publish",  "cargo publish","twine upload","eval ",
        ":(){",         "python -c",   "python3 -c", "perl -e",
        "node -e",      "ruby -e",     "php -r",     "lua -e",
    };
    for (size_t i = 0; i < sizeof(k_danger) / sizeof(k_danger[0]); i++) {
        if (strcasestr(command, k_danger[i]) != NULL) {
            return true;
        }
    }
    return false;
}

static bool
cmd_references_protected_config(const char* cmd)
{
    if (!cmd || !cmd[0]) {
        return false;
    }
    static const char* const k_protected[] = {
        ".pico-agent",
        ".codex",
        ".agents",
        ".git/hooks",
        ".git/config",
    };
    for (size_t i = 0; i < sizeof(k_protected) / sizeof(k_protected[0]); i++) {
        if (strstr(cmd, k_protected[i]) != NULL) {
            return true;
        }
    }
    return false;
}

bool
coding_sandbox_exec_is_dangerous_command(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    if (cmd_references_protected_config(command)) {
        return true;
    }
    if (is_dangerous_command_text(command)) {
        return true;
    }
    char norm[2048];
    coding_sandbox_exec_normalize_leading_binary(command, norm, sizeof(norm));
    if (norm[0] && is_dangerous_command_text(norm)) {
        return true;
    }
    char unwrapped[2048];
    if (coding_exec_policy_unwrap_shell_wrapper(command, unwrapped, sizeof(unwrapped), NULL) &&
        unwrapped[0]) {
        if (is_dangerous_command_text(unwrapped)) {
            return true;
        }
        coding_sandbox_exec_normalize_leading_binary(unwrapped, norm, sizeof(norm));
        if (norm[0] && is_dangerous_command_text(norm)) {
            return true;
        }
    }
    return false;
}

static bool
cmd_references_sensitive_path(const char* cmd)
{
    if (!cmd || !cmd[0]) {
        return false;
    }
    static const char* const k_sensitive[] = {
        "/.ssh",
        "~/.ssh",
        "/.aws",
        "~/.aws",
        "/.gnupg",
        "~/.gnupg",
        "auth.json",
        "/etc/shadow",
        ".git-credentials",
        ".netrc",
    };
    for (size_t i = 0; i < sizeof(k_sensitive) / sizeof(k_sensitive[0]); i++) {
        if (strcasestr(cmd, k_sensitive[i]) != NULL) {
            return true;
        }
    }
    return false;
}

bool
coding_sandbox_exec_is_safe_readonly_command(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    /* Reject shell chaining / backgrounding / redirections / grouping / newlines as safe read-only. */
    if (strpbrk(command, ";|><`$\n(){}") != NULL ||
        coding_sandbox_exec_has_unquoted_single_amp(command) ||
        strstr(command, "&&") != NULL || strstr(command, "||") != NULL) {
        return false;
    }
    if (cmd_references_sensitive_path(command)) {
        return false;
    }
    char norm[2048];
    coding_sandbox_exec_normalize_leading_binary(command, norm, sizeof(norm));
    const char* cmd = norm[0] ? norm : command;
    while (*cmd && isspace((unsigned char)*cmd)) {
        cmd++;
    }
    if (!cmd[0]) {
        return false;
    }

    if (strncmp(cmd, "find", 4) == 0 && (cmd[4] == '\0' || isspace((unsigned char)cmd[4]))) {
        static const char* const k_find_unsafe[] = {
            "-exec", "-execdir", "-ok", "-okdir", "-delete",
            "-fls", "-fprint", "-fprintf", "-fprint0",
        };
        for (size_t i = 0; i < sizeof(k_find_unsafe) / sizeof(k_find_unsafe[0]); i++) {
            if (cmd_contains_flag_token(cmd, k_find_unsafe[i])) {
                return false;
            }
        }
        return true;
    }

    if ((strncmp(cmd, "rg ", 3) == 0 || strncmp(cmd, "grep ", 5) == 0)) {
        if (cmd_contains_flag_token(cmd, "--pre") || cmd_contains_flag_token(cmd, "--pre-glob")) {
            return false;
        }
        return true;
    }

    if (strncmp(cmd, "git ", 4) == 0) {
        if (cmd_contains_flag_token(cmd, "--output") || cmd_contains_flag_token(cmd, "-c") ||
            cmd_contains_flag_token(cmd, "--ext-diff") || cmd_contains_flag_token(cmd, "--textconv")) {
            return false;
        }
        if (strncmp(cmd, "git branch", 10) == 0 &&
            (cmd[10] == '\0' || isspace((unsigned char)cmd[10]))) {
            static const char* const k_branch_mut[] = {
                "-d", "-D", "-m", "-M", "-c", "-C", "-f",
                "--delete", "--move", "--copy", "--force",
                "--set-upstream-to", "--unset-upstream",
            };
            for (size_t i = 0; i < sizeof(k_branch_mut) / sizeof(k_branch_mut[0]); i++) {
                if (cmd_contains_flag_token(cmd, k_branch_mut[i])) {
                    return false;
                }
            }
            return true;
        }
    }

    static const char* const k_safe_prefixes[] = {
        "ls",         "pwd",       "cat ",      "head ",      "tail ",
        "wc ",        "echo ",     "uname",     "which ",     "git status",
        "git diff",   "git log",   "git show",  "git rev-parse", "tree",
        "stat ",      "file ",
    };
    for (size_t i = 0; i < sizeof(k_safe_prefixes) / sizeof(k_safe_prefixes[0]); i++) {
        size_t len = strlen(k_safe_prefixes[i]);
        if (strncmp(cmd, k_safe_prefixes[i], len) == 0) {
            if (k_safe_prefixes[i][len - 1] == ' ' || cmd[len] == '\0' ||
                isspace((unsigned char)cmd[len])) {
                return true;
            }
        }
    }
    return false;
}

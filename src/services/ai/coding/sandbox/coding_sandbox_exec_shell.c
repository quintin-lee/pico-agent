#include "services/ai/coding/sandbox/coding_sandbox_exec_policy_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static bool

has_unquoted_single_amp(const char* command)

{

    if (!command) {

        return false;

    }

    char quote = 0;

    for (const char* p = command; *p; p++) {

        if (quote) {

            if (*p == '\\' && quote == '"' && p[1]) {

                p++;

                continue;

            }

            if (*p == quote) {

                quote = 0;

            }

            continue;

        }

        if (*p == '\\' && p[1]) {

            p++;

            continue;

        }

        if (*p == '\'' || *p == '"') {

            quote = *p;

            continue;

        }

        if (*p == '&') {

            if (p[1] == '&' || (p > command && p[-1] == '&')) {

                return true;

            }

            /* Skip fd redirection forms like 2>&1, >&2, <&0 */

            if (p > command && (p[-1] == '>' || p[-1] == '<')) {

                continue;

            }

            return true;

        }

    }

    return false;

}

bool
coding_sandbox_exec_command_has_shell_chaining(const char* command)

{

    if (!command || !command[0]) {

        return false;

    }

    return strpbrk(command, ";|`\n><") != NULL || has_unquoted_single_amp(command) ||

           strstr(command, "&&") != NULL || strstr(command, "||") != NULL ||

           strstr(command, "$(") != NULL;

}

/* ---- normalize_leading_binary (shared helper) ---- */
void
coding_sandbox_exec_normalize_leading_binary(const char* seg, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!seg || !seg[0]) {
        return;
    }
    const char* p = seg;
    /* Strip leading subshell/grouping tokens like `(rm -rf /)` or `{ ls; }` */
    while (*p && (isspace((unsigned char)*p) || *p == '(' || *p == '{')) {
        p++;
    }
    p = coding_exec_policy_skip_leading_env_assignments(p);
    if (!p || !p[0]) {
        return;
    }
    /* Collapse runs of whitespace and unquote/de-escape the leading command token */
    char   tmp[2048];
    size_t tpos = 0;
    bool   in_lead = true;
    char   quote = 0;
    bool   prev_space = false;
    for (const char* q = p; *q && tpos + 1 < sizeof(tmp); q++) {
        if (in_lead) {
            if (quote) {
                if (*q == '\\' && quote == '"' && q[1]) {
                    tmp[tpos++] = *++q;
                    continue;
                }
                if (*q == quote) {
                    quote = 0;
                    continue;
                }
                tmp[tpos++] = *q;
                continue;
            }
            if (*q == '\\' && q[1] && !isspace((unsigned char)q[1])) {
                tmp[tpos++] = *++q;
                continue;
            }
            if (*q == '\'' || *q == '"') {
                quote = *q;
                continue;
            }
            if (isspace((unsigned char)*q)) {
                in_lead = false;
                if (tpos > 0) {
                    tmp[tpos++] = ' ';
                    prev_space = true;
                }
                continue;
            }
            tmp[tpos++] = *q;
        } else {
            if (quote) {
                if (*q == '\\' && quote == '"' && q[1]) {
                    tmp[tpos++] = *q++;
                    if (tpos + 1 < sizeof(tmp)) {
                        tmp[tpos++] = *q;
                    }
                    continue;
                }
                if (*q == quote) {
                    quote = 0;
                }
                tmp[tpos++] = *q;
                prev_space = false;
                continue;
            }
            if (*q == '\'' || *q == '"') {
                quote = *q;
                tmp[tpos++] = *q;
                prev_space = false;
                continue;
            }
            if (isspace((unsigned char)*q)) {
                if (!prev_space) {
                    tmp[tpos++] = ' ';
                    prev_space = true;
                }
                continue;
            }
            tmp[tpos++] = *q;
            prev_space = false;
        }
    }
    while (tpos > 0 && tmp[tpos - 1] == ' ') {
        tpos--;
    }
    tmp[tpos] = '\0';
    if (!tmp[0]) {
        return;
    }

    /* Find end of first token */
    const char* tok_end = tmp;
    while (*tok_end && !isspace((unsigned char)*tok_end)) {
        tok_end++;
    }
    const char* slash = NULL;
    for (const char* q = tmp; q < tok_end; q++) {
        if (*q == '/') {
            slash = q;
        }
    }
    if (slash && slash + 1 < tok_end) {
        size_t base_len = (size_t)(tok_end - (slash + 1));
        size_t rest_len = strlen(tok_end);
        if (base_len + rest_len + 1 < cap) {
            memcpy(out, slash + 1, base_len);
            memcpy(out + base_len, tok_end, rest_len + 1);
            return;
        }
    }
    snprintf(out, cap, "%s", tmp);
}

/* ---- extract_next_shell_token .. is_safe_readonly_command ---------- */
bool
coding_sandbox_exec_extract_next_shell_token(const char** pp, char* out, size_t cap)
{
    if (!pp || !*pp || !out || cap == 0) {
        return false;
    }
    const char* p = *pp;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (!*p) {
        *pp = p;
        return false;
    }
    size_t pos = 0;
    char   quote = 0;
    while (*p) {
        if (quote) {
            if (*p == '\\' && quote == '"' && p[1]) {
                if (pos + 1 < cap) {
                    out[pos++] = p[1];
                }
                p += 2;
                continue;
            }
            if (*p == quote) {
                quote = 0;
                p++;
                continue;
            }
            if (pos + 1 < cap) {
                out[pos++] = *p;
            }
            p++;
            continue;
        }
        if (*p == '\\' && p[1]) {
            if (pos + 1 < cap) {
                out[pos++] = p[1];
            }
            p += 2;
            continue;
        }
        if (*p == '\'' || *p == '"') {
            quote = *p++;
            continue;
        }
        if (isspace((unsigned char)*p)) {
            break;
        }
        if (pos + 1 < cap) {
            out[pos++] = *p;
        }
        p++;
    }
    out[pos] = '\0';
    *pp = p;
    return true;
}

bool
coding_exec_policy_unwrap_shell_wrapper(const char* seg, char* out, size_t cap, bool* out_was_shell_c)
{
    if (out_was_shell_c) {
        *out_was_shell_c = false;
    }
    if (!seg || !seg[0] || !out || cap == 0) {
        return false;
    }
    char cur[2048];
    snprintf(cur, sizeof(cur), "%s", seg);
    bool unwrapped_any = false;

    for (int depth = 0; depth < 3; depth++) {
        char norm[2048];
        coding_sandbox_exec_normalize_leading_binary(cur, norm, sizeof(norm));
        if (!norm[0]) {
            break;
        }
        const char* p = norm;
        char        tok[256];
        if (!coding_sandbox_exec_extract_next_shell_token(&p, tok, sizeof(tok))) {
            break;
        }
        if (strcmp(tok, "env") == 0) {
            char opt[256];
            const char* save = p;
            while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "--") == 0) {
                    save = p;
                    break;
                }
                if (strcmp(opt, "-u") == 0 || strcmp(opt, "-C") == 0 || strcmp(opt, "-S") == 0) {
                    char skip_arg[256];
                    (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                    save = p;
                    continue;
                }
                if (opt[0] == '-' || strchr(opt, '=') != NULL) {
                    save = p;
                    continue;
                }
                /* Non-flag, non-assignment token is the command start */
                p = save;
                break;
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (*p) {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            break;
        }
        if (strcmp(tok, "nohup") == 0 || strcmp(tok, "command") == 0 ||
            strcmp(tok, "exec") == 0 || strcmp(tok, "time") == 0 ||
            strcmp(tok, "setsid") == 0 || strcmp(tok, "stdbuf") == 0 ||
            strcmp(tok, "eval") == 0 || strcmp(tok, "sudo") == 0) {
            if (strcmp(tok, "stdbuf") == 0 || strcmp(tok, "sudo") == 0) {
                char opt[128];
                const char* save = p;
                while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                    if (strcmp(opt, "--") == 0) {
                        save = p;
                        break;
                    }
                    if ((strcmp(tok, "sudo") == 0 &&
                         (strcmp(opt, "-u") == 0 || strcmp(opt, "-g") == 0 ||
                          strcmp(opt, "-C") == 0 || strcmp(opt, "-h") == 0)) ||
                        (strcmp(tok, "stdbuf") == 0 &&
                         (strcmp(opt, "-i") == 0 || strcmp(opt, "-o") == 0 ||
                          strcmp(opt, "-e") == 0))) {
                        char skip_arg[128];
                        (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                        save = p;
                        continue;
                    }
                    if (opt[0] == '-') {
                        save = p;
                        continue;
                    }
                    p = save;
                    break;
                }
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (strcmp(tok, "eval") == 0 && *p) {
                char inner_eval[2048];
                if (coding_sandbox_exec_extract_next_shell_token(&p, inner_eval, sizeof(inner_eval)) && inner_eval[0]) {
                    snprintf(cur, sizeof(cur), "%s", inner_eval);
                    unwrapped_any = true;
                    if (out_was_shell_c) {
                        *out_was_shell_c = true;
                    }
                    continue;
                }
            }
            if (*p && *p != '-') {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            if (strcmp(tok, "command") == 0 && p[0] == '-' && (p[1] == 'v' || p[1] == 'V')) {
                break;
            }
            break;
        }
        if (strcmp(tok, "nice") == 0) {
            char opt[128];
            const char* save = p;
            while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "-n") == 0 || strcmp(opt, "--adjustment") == 0) {
                    char skip_arg[128];
                    (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                    save = p;
                    continue;
                }
                if (opt[0] == '-') {
                    save = p;
                    continue;
                }
                p = save;
                break;
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (*p) {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            break;
        }
        if (strcmp(tok, "timeout") == 0) {
            char opt[128];
            bool skipped_duration = false;
            const char* save = p;
            while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "--") == 0) {
                    save = p;
                    continue;
                }
                if (strcmp(opt, "-s") == 0 || strcmp(opt, "-k") == 0 ||
                    strcmp(opt, "--signal") == 0 || strcmp(opt, "--kill-after") == 0) {
                    char skip_arg[128];
                    (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                    save = p;
                    continue;
                }
                if (!skipped_duration && opt[0] == '-') {
                    save = p;
                    continue;
                }
                if (!skipped_duration) {
                    skipped_duration = true;
                    save = p;
                    continue;
                }
                p = save;
                break;
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (skipped_duration && *p) {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            break;
        }
        if (strcmp(tok, "sh") == 0 || strcmp(tok, "bash") == 0 || strcmp(tok, "zsh") == 0 ||
            strcmp(tok, "dash") == 0 || strcmp(tok, "ash") == 0) {
            char opt[128];
            bool saw_c = false;
            while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "--") == 0) {
                    break;
                }
                if (opt[0] != '-') {
                    break;
                }
                if (opt[1] == '-') {
                    if (strcmp(opt, "--login") == 0 || strcmp(opt, "--noprofile") == 0 ||
                        strcmp(opt, "--norc") == 0) {
                        continue;
                    }
                    break;
                }
                if (strchr(opt + 1, 'c') != NULL) {
                    saw_c = true;
                    break;
                }
            }
            if (saw_c) {
                const char* save_c = p;
                char        maybe_dd[16];
                if (coding_sandbox_exec_extract_next_shell_token(&p, maybe_dd, sizeof(maybe_dd)) &&
                    strcmp(maybe_dd, "--") != 0) {
                    p = save_c;
                }
                char inner[2048];
                if (coding_sandbox_exec_extract_next_shell_token(&p, inner, sizeof(inner)) && inner[0]) {
                    snprintf(cur, sizeof(cur), "%s", inner);
                    unwrapped_any = true;
                    if (out_was_shell_c) {
                        *out_was_shell_c = true;
                    }
                    continue;
                }
            }
            break;
        }
        break;
    }

    if (unwrapped_any) {
        snprintf(out, cap, "%s", cur);
    } else {
        out[0] = '\0';
    }
    return unwrapped_any;
}

static bool
cmd_contains_flag_token(const char* cmd, const char* flag)
{
    if (!cmd || !flag || !flag[0]) {
        return false;
    }
    size_t flen = strlen(flag);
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

bool
coding_sandbox_exec_is_dangerous_command(const char* command)
{
    if (!command || !command[0]) {
        return false;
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
    if (coding_exec_policy_unwrap_shell_wrapper(command, unwrapped, sizeof(unwrapped), NULL) && unwrapped[0]) {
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
    if (strpbrk(command, ";|><`$\n(){}") != NULL || has_unquoted_single_amp(command) ||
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

const char*
coding_exec_policy_skip_leading_env_assignments(const char* seg)
{
    const char* p = seg;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        /* Check KEY=VALUE prefix */
        if (isalpha((unsigned char)*p) || *p == '_') {
            const char* k = p + 1;
            while (*k && (isalnum((unsigned char)*k) || *k == '_')) {
                k++;
            }
            if (*k == '=') {
                p = k + 1;
                char quote = 0;
                while (*p) {
                    if (quote) {
                        if (*p == '\\' && quote == '"' && p[1]) {
                            p += 2;
                            continue;
                        }
                        if (*p == quote) {
                            quote = 0;
                        }
                        p++;
                    } else if (*p == '\'' || *p == '"') {
                        quote = *p++;
                    } else if (*p == '\\' && p[1]) {
                        p += 2;
                    } else if (isspace((unsigned char)*p)) {
                        break;
                    } else {
                        p++;
                    }
                }
                continue;
            }
        }
        break;
    }
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

#include "services/ai/coding/sandbox/coding_sandbox_exec_policy_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

bool
coding_sandbox_exec_has_unquoted_single_amp(const char* command)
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
    return strpbrk(command, ";|`\n><") != NULL ||
           coding_sandbox_exec_has_unquoted_single_amp(command) ||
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
        snprintf(out, cap, "%s", slash + 1);
        return;
    }
    snprintf(out, cap, "%s", tmp);
}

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

static void
skip_ws(const char** pp)
{
    while (**pp && isspace((unsigned char)**pp)) {
        (*pp)++;
    }
}

static bool
token_in_list(const char* tok, const char* const* list, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (strcmp(tok, list[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void
skip_wrapper_opts(const char**        pp,
                  const char* const*  arg_opts,
                  size_t              arg_opt_count,
                  bool                stop_on_assign)
{
    char        opt[256];
    const char* p = *pp;
    const char* save = p;
    while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
        if (strcmp(opt, "--") == 0) {
            save = p;
            break;
        }
        if (token_in_list(opt, arg_opts, arg_opt_count)) {
            char skip_arg[256];
            (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
            save = p;
            continue;
        }
        if (opt[0] == '-' || (stop_on_assign && strchr(opt, '=') != NULL)) {
            save = p;
            continue;
        }
        p = save;
        break;
    }
    skip_ws(&p);
    *pp = p;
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
            static const char* const k_env_args[] = {"-u", "-C", "-S"};
            skip_wrapper_opts(&p, k_env_args, 3, true);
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
            if (strcmp(tok, "sudo") == 0) {
                static const char* const k_sudo_args[] = {"-u", "-g", "-C", "-h"};
                skip_wrapper_opts(&p, k_sudo_args, 4, false);
            } else if (strcmp(tok, "stdbuf") == 0) {
                static const char* const k_stdbuf_args[] = {"-i", "-o", "-e"};
                skip_wrapper_opts(&p, k_stdbuf_args, 3, false);
            } else {
                skip_ws(&p);
            }
            if (strcmp(tok, "eval") == 0 && *p) {
                char inner_eval[2048];
                if (coding_sandbox_exec_extract_next_shell_token(&p, inner_eval, sizeof(inner_eval)) &&
                    inner_eval[0]) {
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
            static const char* const k_nice_args[] = {"-n", "--adjustment"};
            skip_wrapper_opts(&p, k_nice_args, 2, false);
            if (*p) {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            break;
        }
        if (strcmp(tok, "timeout") == 0) {
            static const char* const k_to_args[] = {"-s", "-k", "--signal", "--kill-after"};
            char        opt[128];
            bool        skipped_duration = false;
            const char* save = p;
            while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "--") == 0) { save = p; continue; }
                if (token_in_list(opt, k_to_args, 4)) {
                    char skip_arg[128];
                    (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                    save = p;
                    continue;
                }
                if (!skipped_duration && opt[0] == '-') { save = p; continue; }
                if (!skipped_duration) { skipped_duration = true; save = p; continue; }
                p = save;
                break;
            }
            skip_ws(&p);
            if (skipped_duration && *p) {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            break;
        }
        static const char* const k_shells[] = {"sh", "bash", "zsh", "dash", "ash"};
        if (token_in_list(tok, k_shells, 5)) {
            char opt[128];
            bool saw_c = false;
            while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "--") == 0 || opt[0] != '-') break;
                if (opt[1] == '-') {
                    static const char* const k_sh_long[] = {"--login", "--noprofile", "--norc"};
                    if (token_in_list(opt, k_sh_long, 3)) continue;
                    /* Options that take a separate argument value (e.g.
                     * --rcfile /dev/null, --init-file <(cmd)): consume the
                     * value so it is never mistaken for the -c script. An
                     * unrecognized long option aborts unwrapping (fail
                     * closed) instead of guessing. */
                    static const char* const k_sh_long_arg[] = {
                        "--rcfile", "--init-file",
                    };
                    if (token_in_list(opt, k_sh_long_arg, 2)) {
                        char skip_val[256];
                        (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_val, sizeof(skip_val));
                        continue;
                    }
                    if (strchr(opt + 2, '=') != NULL) continue; /* long option with inline value */
                    break;
                }
                if (strchr(opt + 1, 'c') != NULL) { saw_c = true; break; }
            }
            if (saw_c) {
                const char* save_c = p;
                char        maybe_dd[16];
                if (coding_sandbox_exec_extract_next_shell_token(&p, maybe_dd, sizeof(maybe_dd)) &&
                    strcmp(maybe_dd, "--") != 0) {
                    p = save_c;
                }
                char inner[2048];
                if (coding_sandbox_exec_extract_next_shell_token(&p, inner, sizeof(inner)) &&
                    inner[0]) {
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

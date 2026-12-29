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

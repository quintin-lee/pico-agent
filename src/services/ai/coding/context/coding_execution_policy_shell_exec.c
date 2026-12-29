#include "services/ai/coding/context/coding_execution_policy_internal.h"
#include "services/ai/coding/context/coding_execution_policy.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
token_head(const char* token, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    const char* slash = NULL;
    for (const char* p = token; p && *p; p++) {
        if (*p == '/' || *p == '\\') {
            slash = p;
        }
    }
    const char* base = slash ? slash + 1 : (token ? token : "");
    size_t      i = 0;
    while (base[i] && i + 1 < cap) {
        out[i] = (char)tolower((unsigned char)base[i]);
        i++;
    }
    out[i] = '\0';
    size_t len = i;
    if (len > 4 && strcmp(out + len - 4, ".exe") == 0) {
        out[len - 4] = '\0';
    }
}

static bool
is_env_assignment(const char* tok)
{
    if (!tok || !tok[0] || tok[0] == '=') {
        return false;
    }
    if (!(isalpha((unsigned char)tok[0]) || tok[0] == '_')) {
        return false;
    }
    for (const char* p = tok + 1; *p; p++) {
        if (*p == '=') {
            return p > tok;
        }
        if (!(isalnum((unsigned char)*p) || *p == '_')) {
            return false;
        }
    }
    return false;
}

static bool
opt_takes_next(const char* tok, const char* takes)
{
    return tok && tok[0] == '-' && tok[1] && !tok[2] && strchr(takes, tok[1]) != NULL;
}

static void
skip_wrapper_args(coding_exec_words_t* w, int* idx, const char* takes)
{
    while (*idx < w->len && w->items[*idx][0] == '-') {
        if (opt_takes_next(w->items[*idx], takes) && *idx + 1 < w->len) {
            *idx += 2;
        } else {
            (*idx)++;
        }
    }
}

static unsigned shell_flags_rec(const char* command, int depth, bool* ambiguous);

static bool
is_shell_keyword(const char* tok)
{
    static const char* const k_keywords[] = {"if", "then", "else", "elif", "fi", "do", "done",
        "while", "until", "for", "case", "esac", "!", "{", "}", "function", "select", "in"};
    if (!tok) {
        return false;
    }
    for (size_t i = 0; i < sizeof(k_keywords) / sizeof(k_keywords[0]); i++) {
        if (strcmp(tok, k_keywords[i]) == 0) return true;
    }
    return false;
}

static unsigned
rec_join_args(const coding_exec_words_t* w,
              int                         start,
              const char*                 prefix,
              int                         depth,
              bool*                       ambiguous)
{
    size_t total = (prefix && prefix[0]) ? strlen(prefix) + 2 : 1;
    for (int j = start; j < w->len; j++) total += strlen(w->items[j]) + 1;
    char* joined = (char*)malloc(total);
    if (!joined) {
        *ambiguous = true;
        return 0;
    }
    joined[0] = '\0';
    if (prefix && prefix[0]) strcat(joined, prefix);
    for (int j = start; j < w->len; j++) {
        if (joined[0]) strcat(joined, " ");
        strcat(joined, w->items[j]);
    }
    unsigned flags = shell_flags_rec(joined, depth + 1, ambiguous);
    free(joined);
    return flags;
}

static unsigned
segment_flags(coding_exec_words_t* w, int depth, bool* ambiguous)
{
    if (!w || w->len <= 0) {
        return 0;
    }
    int i = 0;
    for (;;) {
        while (i < w->len &&
               (is_env_assignment(w->items[i]) || is_shell_keyword(w->items[i]))) {
            i++;
        }
        if (i >= w->len) {
            return 0;
        }
        char head[128];
        token_head(w->items[i], head, sizeof(head));
        if (strcmp(head, "sudo") == 0 || strcmp(head, "doas") == 0) {
            i++;
            skip_wrapper_args(w, &i, "ugChprtUTD");
            continue;
        }
        if (strcmp(head, "env") == 0) {
            i++;
            while (i < w->len) {
                const char* t = w->items[i];
                if (is_env_assignment(t)) {
                    i++;
                    continue;
                }
                if (strcmp(t, "-S") == 0 || strcmp(t, "--split-string") == 0) {
                    if (i + 1 >= w->len) {
                        return 0;
                    }
                    return rec_join_args(w, i + 1, NULL, depth, ambiguous);
                }
                if (strncmp(t, "--split-string=", 15) == 0) {
                    return rec_join_args(w, i + 1, t + 15, depth, ambiguous);
                }
                if (strncmp(t, "-S", 2) == 0 && t[2] != '\0') {
                    return rec_join_args(w, i + 1, t + 2, depth, ambiguous);
                }
                if (t[0] != '-') {
                    break;
                }
                if (opt_takes_next(t, "uCS") && i + 1 < w->len) {
                    i += 2;
                } else {
                    i++;
                }
            }
            continue;
        }
        if (strcmp(head, "timeout") == 0) {
            i++;
            skip_wrapper_args(w, &i, "sk");
            if (i < w->len) {
                i++;
            }
            continue;
        }
        if (strcmp(head, "nice") == 0) {
            i++;
            while (i < w->len && w->items[i][0] == '-') {
                if (opt_takes_next(w->items[i], "n") && i + 1 < w->len) {
                    i += 2;
                } else {
                    i++;
                }
            }
            continue;
        }
        if (strcmp(head, "ionice") == 0) {
            i++;
            skip_wrapper_args(w, &i, "cnpuP");
            continue;
        }
        if (strcmp(head, "stdbuf") == 0) {
            i++;
            skip_wrapper_args(w, &i, "ioe");
            continue;
        }
        if (strcmp(head, "time") == 0 || strcmp(head, "command") == 0) {
            i++;
            skip_wrapper_args(w, &i, "");
            continue;
        }
        if (strcmp(head, "builtin") == 0 || strcmp(head, "call") == 0 ||
            strcmp(head, "nohup") == 0 || strcmp(head, "setsid") == 0 ||
            strcmp(head, "chronic") == 0) {
            i++;
            continue;
        }
        if (strcmp(head, "exec") == 0) {
            i++;
            skip_wrapper_args(w, &i, "a");
            continue;
        }
        break;
    }
    if (i >= w->len) {
        return 0;
    }
    unsigned flags = coding_exec_policy_classify_argv((const char* const*)(w->items + i), w->len - i);
    char     head[128];
    token_head(w->items[i], head, sizeof(head));
    bool is_shell = strcmp(head, "bash") == 0 || strcmp(head, "sh") == 0 ||
                    strcmp(head, "zsh") == 0 || strcmp(head, "fish") == 0 ||
                    strcmp(head, "dash") == 0 || strcmp(head, "ksh") == 0;
    if (is_shell) {
        for (int j = i + 1; j < w->len; j++) {
            const char* t = w->items[j];
            if (t[0] == '-' && t[1] != '-' && strchr(t + 1, 'c')) {
                if (j + 1 < w->len) {
                    flags |= shell_flags_rec(w->items[j + 1], depth + 1, ambiguous);
                }
                break;
            }
        }
    } else if (strcmp(head, "eval") == 0 && i + 1 < w->len) {
        flags |= rec_join_args(w, i + 1, NULL, depth, ambiguous);
    } else if (strcmp(head, "xargs") == 0) {
        int j = i + 1;
        while (j < w->len && w->items[j][0] == '-') {
            if (opt_takes_next(w->items[j], "nIPLsdaE") && j + 1 < w->len) {
                j += 2;
            } else {
                j++;
            }
        }
        if (j < w->len) {
            flags |= coding_exec_policy_classify_argv((const char* const*)(w->items + j), w->len - j);
        }
    }
    return flags;
}

static unsigned
shell_flags_rec(const char* command, int depth, bool* ambiguous)
{
    if (depth > 6) {
        *ambiguous = true;
        return 0;
    }
    coding_exec_segments_t segs = {0};
    if (!coding_exec_policy_lex_segments(command, &segs)) {
        *ambiguous = true;
        coding_exec_policy_segments_free(&segs);
        return 0;
    }
    unsigned flags = 0;
    for (int i = 0; i < segs.len && !*ambiguous; i++) {
        flags |= segment_flags(segs.items[i], depth, ambiguous);
    }
    coding_exec_policy_segments_free(&segs);
    return flags;
}

bool
coding_exec_policy_shell_blocked(unsigned policy, const char* command)
{
    if (policy == 0) {
        return false;
    }
    if (policy & CODING_EXEC_POLICY_NO_SHELL) {
        return true;
    }
    if (!command) {
        return false;
    }
    const char* p = command;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (!*p) {
        return false;
    }
    bool     ambiguous = false;
    unsigned flags = shell_flags_rec(p, 0, &ambiguous);
    if (ambiguous) {
        return true;
    }
    return (flags & policy) != 0;
}

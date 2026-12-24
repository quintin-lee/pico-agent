#include "services/ai/coding/sandbox/coding_sandbox_exec_policy_priv.h"

#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

/* -------------------------------------------------------------------------- */
/* Codex Starlark-subset .rules parser (prefix_rule)                          */
/* -------------------------------------------------------------------------- */

void
coding_exec_rules_skip_ws_and_comments(const char** pp)
{
    const char* p = *pp;
    while (*p) {
        if (isspace((unsigned char)*p)) {
            p++;
            continue;
        }
        if (*p == '#') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        break;
    }
    *pp = p;
}

bool
coding_exec_rules_parse_quoted_string(const char** pp, char* out, size_t cap)
{
    coding_exec_rules_skip_ws_and_comments(pp);
    const char* p = *pp;
    if (*p != '"' && *p != '\'') {
        return false;
    }
    char   q = *p++;
    size_t pos = 0;
    while (*p && *p != q) {
        char ch = *p++;
        if (ch == '\\' && *p) {
            char esc = *p++;
            if (esc == 'n') {
                ch = '\n';
            } else if (esc == 't') {
                ch = '\t';
            } else {
                ch = esc;
            }
        }
        if (out && pos + 1 < cap) {
            out[pos++] = ch;
        }
    }
    if (*p != q) {
        return false;
    }
    p++;
    if (out && cap > 0) {
        out[pos] = '\0';
    }
    *pp = p;
    return true;
}

void
coding_exec_rules_skip_balanced_brackets(const char** pp)
{
    const char* p = *pp;
    if (*p != '[') {
        return;
    }
    int  depth = 0;
    char quote = 0;
    while (*p) {
        if (quote) {
            if (*p == '\\' && p[1]) {
                p += 2;
                continue;
            }
            if (*p == quote) {
                quote = 0;
            }
            p++;
            continue;
        }
        if (*p == '#') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        if (*p == '"' || *p == '\'') {
            quote = *p++;
            continue;
        }
        if (*p == '[') {
            depth++;
        } else if (*p == ']') {
            depth--;
            if (depth == 0) {
                p++;
                break;
            }
        }
        p++;
    }
    *pp = p;
}

size_t
coding_exec_rules_parse_pattern_combos(const char** pp, char combos[][128], size_t max_combos)
{
    const char* p = *pp;
    if (*p != '[' || max_combos == 0) {
        return 0;
    }
    p++;
    size_t combo_count = 1;
    combos[0][0] = '\0';
    while (*p) {
        coding_exec_rules_skip_ws_and_comments(&p);
        if (*p == ']') {
            p++;
            break;
        }
        if (*p == ',') {
            p++;
            continue;
        }
        char   alts[16][64];
        size_t alt_cnt = 0;
        if (*p == '[') {
            p++;
            while (*p) {
                coding_exec_rules_skip_ws_and_comments(&p);
                if (*p == ']') {
                    p++;
                    break;
                }
                if (*p == ',') {
                    p++;
                    continue;
                }
                char s[64] = {0};
                if (!coding_exec_rules_parse_quoted_string(&p, s, sizeof(s))) {
                    break;
                }
                if (s[0] && alt_cnt < 16) {
                    snprintf(alts[alt_cnt++], sizeof(alts[0]), "%s", s);
                }
            }
        } else if (*p == '"' || *p == '\'') {
            char s[64] = {0};
            if (coding_exec_rules_parse_quoted_string(&p, s, sizeof(s)) && s[0]) {
                snprintf(alts[alt_cnt++], sizeof(alts[0]), "%s", s);
            }
        } else {
            break;
        }
        if (alt_cnt == 0) {
            continue;
        }
        char   next_combos[32][128];
        size_t limit = max_combos < 32 ? max_combos : 32;
        size_t next_cnt = 0;
        for (size_t ci = 0; ci < combo_count && next_cnt < limit; ci++) {
            size_t clen = strnlen(combos[ci], sizeof(combos[0]) - 1);
            for (size_t ai = 0; ai < alt_cnt && next_cnt < limit; ai++) {
                size_t alen = strnlen(alts[ai], sizeof(alts[0]) - 1);
                char*  dst = next_combos[next_cnt++];
                size_t dpos = 0;
                if (clen > 0) {
                    size_t copy_c =
                        clen < sizeof(next_combos[0]) - 1 ? clen : sizeof(next_combos[0]) - 1;
                    memcpy(dst, combos[ci], copy_c);
                    dpos = copy_c;
                    if (dpos + 1 < sizeof(next_combos[0])) {
                        dst[dpos++] = ' ';
                    }
                }
                size_t rem = (dpos + 1 < sizeof(next_combos[0]))
                                 ? (sizeof(next_combos[0]) - 1 - dpos)
                                 : 0;
                size_t copy_a = alen < rem ? alen : rem;
                if (copy_a > 0) {
                    memcpy(dst + dpos, alts[ai], copy_a);
                    dpos += copy_a;
                }
                dst[dpos] = '\0';
            }
        }
        combo_count = next_cnt;
        for (size_t ci = 0; ci < combo_count; ci++) {
            memcpy(combos[ci], next_combos[ci], sizeof(combos[0]));
            combos[ci][sizeof(combos[0]) - 1] = '\0';
        }
    }
    *pp = p;
    return combo_count;
}

ai_exec_rule_action_t
coding_exec_rules_parse_decision(const char** pp)
{
    char dec[32] = {0};
    if (!coding_exec_rules_parse_quoted_string(pp, dec, sizeof(dec))) {
        return AI_EXEC_RULE_NONE;
    }
    if (strcasecmp(dec, "allow") == 0) {
        return AI_EXEC_RULE_ALLOW;
    }
    if (strcasecmp(dec, "prompt") == 0) {
        return AI_EXEC_RULE_PROMPT;
    }
    if (strcasecmp(dec, "forbidden") == 0 || strcasecmp(dec, "forbid") == 0) {
        return AI_EXEC_RULE_FORBID;
    }
    return AI_EXEC_RULE_NONE;
}

char*
coding_exec_rules_read_file_text(const char* path, bool allow_empty, char* err_buf, size_t err_cap)
{
    if (!path || !path[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "rules file path is empty");
        }
        return NULL;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "cannot open rules file: %s", path);
        }
        return NULL;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode) ||
        (allow_empty ? st.st_size < 0 : st.st_size <= 0) || st.st_size > 512 * 1024) {
        fclose(fp);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid or oversized rules file: %s", path);
        }
        return NULL;
    }
    char* buf = (char*)malloc((size_t)st.st_size + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t nread = fread(buf, 1, (size_t)st.st_size, fp);
    fclose(fp);
    buf[nread] = '\0';
    return buf;
}

static int
rules_filename_cmp(const void* a, const void* b)
{
    const char* const* sa = (const char* const*)a;
    const char* const* sb = (const char* const*)b;
    return strcmp(*sa, *sb);
}

size_t
coding_exec_policy_parse_rules_text(const char*            text,
                                    ai_exec_policy_rule_t* out_rules,
                                    size_t                 max_rules)
{
    if (!text || !text[0] || !out_rules || max_rules == 0) {
        return 0;
    }

    size_t      added = 0;
    const char* p = text;
    while (*p && added < max_rules) {
        coding_exec_rules_skip_ws_and_comments(&p);
        if (!*p) {
            break;
        }
        if (strncmp(p, "prefix_rule", 11) == 0 &&
            !(isalnum((unsigned char)p[11]) || p[11] == '_')) {
            p += 11;
            coding_exec_rules_skip_ws_and_comments(&p);
            if (*p != '(') {
                continue;
            }
            p++;

            char                  combos[32][128];
            size_t                combo_count = 0;
            ai_exec_rule_action_t action = AI_EXEC_RULE_NONE;
            char                  justification[160] = {0};

            while (*p) {
                coding_exec_rules_skip_ws_and_comments(&p);
                if (*p == ')') {
                    p++;
                    break;
                }
                if (*p == ',') {
                    p++;
                    continue;
                }
                const char* kstart = p;
                while (*p && (isalnum((unsigned char)*p) || *p == '_')) {
                    p++;
                }
                size_t klen = (size_t)(p - kstart);
                if (klen == 0) {
                    p++;
                    continue;
                }
                char key[64] = {0};
                if (klen < sizeof(key)) {
                    memcpy(key, kstart, klen);
                }
                coding_exec_rules_skip_ws_and_comments(&p);
                if (*p != '=') {
                    continue;
                }
                p++;
                coding_exec_rules_skip_ws_and_comments(&p);

                if (strcmp(key, "pattern") == 0 && *p == '[') {
                    combo_count = coding_exec_rules_parse_pattern_combos(&p, combos, 32);
                } else if (strcmp(key, "decision") == 0) {
                    ai_exec_rule_action_t parsed = coding_exec_rules_parse_decision(&p);
                    if (parsed != AI_EXEC_RULE_NONE) {
                        action = parsed;
                    }
                } else if (strcmp(key, "justification") == 0) {
                    (void)coding_exec_rules_parse_quoted_string(
                        &p, justification, sizeof(justification));
                } else if (*p == '[') {
                    coding_exec_rules_skip_balanced_brackets(&p);
                } else if (*p == '"' || *p == '\'') {
                    char dummy[8];
                    (void)coding_exec_rules_parse_quoted_string(&p, dummy, sizeof(dummy));
                }
            }

            if (action != AI_EXEC_RULE_NONE && combo_count > 0) {
                for (size_t ci = 0; ci < combo_count && added < max_rules; ci++) {
                    if (!combos[ci][0]) {
                        continue;
                    }
                    memcpy(out_rules[added].prefix,
                           combos[ci],
                           sizeof(out_rules[added].prefix) - 1);
                    out_rules[added].prefix[sizeof(out_rules[added].prefix) - 1] = '\0';
                    out_rules[added].action = action;
                    snprintf(out_rules[added].justification,
                             sizeof(out_rules[added].justification),
                             "%s",
                             justification);
                    added++;
                }
            }
            continue;
        }
        /* Advance to next line if unrecognized token */
        while (*p && *p != '\n') {
            p++;
        }
    }

    return added;
}

size_t
coding_exec_policy_parse_rules_file(const char*            path,
                                    ai_exec_policy_rule_t* out_rules,
                                    size_t                 max_rules)
{
    if (!path || !path[0] || !out_rules || max_rules == 0) {
        return 0;
    }
    char* buf = coding_exec_rules_read_file_text(path, false, NULL, 0);
    if (!buf) {
        return 0;
    }
    size_t added = coding_exec_policy_parse_rules_text(buf, out_rules, max_rules);
    free(buf);
    return added;
}

size_t
coding_exec_policy_load_rules_dir(const char*            dir_path,
                                  ai_exec_policy_rule_t* out_rules,
                                  size_t                 max_rules)
{
    if (!dir_path || !dir_path[0] || !out_rules || max_rules == 0) {
        return 0;
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return 0;
    }
    char*          names[64];
    size_t         nfiles = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL && nfiles < 64) {
        size_t len = strlen(ent->d_name);
        if (len > 6 && strcmp(ent->d_name + len - 6, ".rules") == 0) {
            names[nfiles] = strdup(ent->d_name);
            if (names[nfiles]) {
                nfiles++;
            }
        }
    }
    closedir(d);

    if (nfiles > 1) {
        qsort(names, nfiles, sizeof(char*), rules_filename_cmp);
    }

    size_t total = 0;
    for (size_t i = 0; i < nfiles && total < max_rules; i++) {
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir_path, names[i]) < (int)sizeof(full)) {
            total += coding_exec_policy_parse_rules_file(
                full, out_rules + total, max_rules - total);
        }
    }
    for (size_t i = 0; i < nfiles; i++) {
        free(names[i]);
    }
    return total;
}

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

static void
rules_skip_ws_and_comments(const char** pp)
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

static bool
rules_parse_quoted_string(const char** pp, char* out, size_t cap)
{
    rules_skip_ws_and_comments(pp);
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

static void
rules_skip_balanced_brackets(const char** pp)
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
        rules_skip_ws_and_comments(&p);
        if (!*p) {
            break;
        }
        if (strncmp(p, "prefix_rule", 11) == 0 &&
            !(isalnum((unsigned char)p[11]) || p[11] == '_')) {
            p += 11;
            rules_skip_ws_and_comments(&p);
            if (*p != '(') {
                continue;
            }
            p++;

            char                  combos[32][128];
            size_t                combo_count = 0;
            ai_exec_rule_action_t action = AI_EXEC_RULE_NONE;
            char                  justification[160] = {0};

            while (*p) {
                rules_skip_ws_and_comments(&p);
                if (*p == ')') {
                    p++;
                    break;
                }
                if (*p == ',') {
                    p++;
                    continue;
                }
                /* Parse keyword identifier */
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
                rules_skip_ws_and_comments(&p);
                if (*p != '=') {
                    continue;
                }
                p++;
                rules_skip_ws_and_comments(&p);

                if (strcmp(key, "pattern") == 0 && *p == '[') {
                    p++;
                    combo_count = 1;
                    combos[0][0] = '\0';
                    while (*p) {
                        rules_skip_ws_and_comments(&p);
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
                                rules_skip_ws_and_comments(&p);
                                if (*p == ']') {
                                    p++;
                                    break;
                                }
                                if (*p == ',') {
                                    p++;
                                    continue;
                                }
                                char s[64] = {0};
                                if (!rules_parse_quoted_string(&p, s, sizeof(s))) {
                                    break;
                                }
                                if (s[0] && alt_cnt < 16) {
                                    snprintf(alts[alt_cnt++], sizeof(alts[0]), "%s", s);
                                }
                            }
                        } else if (*p == '"' || *p == '\'') {
                            char s[64] = {0};
                            if (rules_parse_quoted_string(&p, s, sizeof(s)) && s[0]) {
                                snprintf(alts[alt_cnt++], sizeof(alts[0]), "%s", s);
                            }
                        } else {
                            break;
                        }
                        if (alt_cnt == 0) {
                            continue;
                        }
                        char   next_combos[32][128];
                        size_t next_cnt = 0;
                        for (size_t ci = 0; ci < combo_count && next_cnt < 32; ci++) {
                            size_t clen = strnlen(combos[ci], sizeof(combos[0]) - 1);
                            for (size_t ai = 0; ai < alt_cnt && next_cnt < 32; ai++) {
                                size_t alen = strnlen(alts[ai], sizeof(alts[0]) - 1);
                                char*  dst = next_combos[next_cnt++];
                                size_t dpos = 0;
                                if (clen > 0) {
                                    size_t copy_c = clen < sizeof(next_combos[0]) - 1 ? clen : sizeof(next_combos[0]) - 1;
                                    memcpy(dst, combos[ci], copy_c);
                                    dpos = copy_c;
                                    if (dpos + 1 < sizeof(next_combos[0])) {
                                        dst[dpos++] = ' ';
                                    }
                                }
                                size_t rem = (dpos + 1 < sizeof(next_combos[0])) ? (sizeof(next_combos[0]) - 1 - dpos) : 0;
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
                } else if (strcmp(key, "decision") == 0) {
                    char dec[32] = {0};
                    if (rules_parse_quoted_string(&p, dec, sizeof(dec))) {
                        if (strcasecmp(dec, "allow") == 0) {
                            action = AI_EXEC_RULE_ALLOW;
                        } else if (strcasecmp(dec, "prompt") == 0) {
                            action = AI_EXEC_RULE_PROMPT;
                        } else if (strcasecmp(dec, "forbidden") == 0 ||
                                   strcasecmp(dec, "forbid") == 0) {
                            action = AI_EXEC_RULE_FORBID;
                        }
                    }
                } else if (strcmp(key, "justification") == 0) {
                    (void)rules_parse_quoted_string(&p, justification, sizeof(justification));
                } else if (*p == '[') {
                    rules_skip_balanced_brackets(&p);
                } else if (*p == '"' || *p == '\'') {
                    char dummy[8];
                    (void)rules_parse_quoted_string(&p, dummy, sizeof(dummy));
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
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return 0;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 512 * 1024) {
        fclose(fp);
        return 0;
    }
    char* buf = (char*)malloc((size_t)st.st_size + 1);
    if (!buf) {
        fclose(fp);
        return 0;
    }
    size_t nread = fread(buf, 1, (size_t)st.st_size, fp);
    fclose(fp);
    buf[nread] = '\0';

    size_t added = coding_exec_policy_parse_rules_text(buf, out_rules, max_rules);
    free(buf);
    return added;
}

static size_t
rules_parse_example_list(const char** pp, char out_cmds[][256], size_t max_cmds)
{
    size_t cnt = 0;
    const char* p = *pp;
    if (*p != '[') {
        return 0;
    }
    p++;
    while (*p) {
        rules_skip_ws_and_comments(&p);
        if (*p == ']') {
            p++;
            break;
        }
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == '"' || *p == '\'') {
            char cmd[256] = {0};
            if (!rules_parse_quoted_string(&p, cmd, sizeof(cmd))) {
                break;
            }
            if (cmd[0] && cnt < max_cmds) {
                snprintf(out_cmds[cnt++], 256, "%s", cmd);
            }
        } else if (*p == '[') {
            p++;
            char   cmd[256] = {0};
            size_t pos = 0;
            while (*p) {
                rules_skip_ws_and_comments(&p);
                if (*p == ']') {
                    p++;
                    break;
                }
                if (*p == ',') {
                    p++;
                    continue;
                }
                char tok[128] = {0};
                if (!rules_parse_quoted_string(&p, tok, sizeof(tok))) {
                    break;
                }
                if (tok[0]) {
                    if (pos > 0 && pos + 1 < sizeof(cmd)) {
                        cmd[pos++] = ' ';
                    }
                    size_t tlen = strlen(tok);
                    size_t rem = sizeof(cmd) - 1 - pos;
                    size_t take = tlen < rem ? tlen : rem;
                    if (take > 0) {
                        memcpy(cmd + pos, tok, take);
                        pos += take;
                    }
                    cmd[pos] = '\0';
                }
            }
            if (cmd[0] && cnt < max_cmds) {
                snprintf(out_cmds[cnt++], 256, "%s", cmd);
            }
        } else {
            break;
        }
    }
    *pp = p;
    return cnt;
}

static bool
rule_combos_match_command(char combos[][128], size_t combo_count, const char* cmd)
{
    char norm[2048];
    coding_sandbox_exec_normalize_leading_binary(cmd, norm, sizeof(norm));
    const char* p = norm[0] ? norm : coding_exec_policy_skip_leading_env_assignments(cmd);
    if (!p || !p[0]) {
        return false;
    }
    for (size_t i = 0; i < combo_count; i++) {
        const char* pfx = combos[i];
        size_t      plen = strlen(pfx);
        if (plen == 0) {
            continue;
        }
        if (strncmp(p, pfx, plen) == 0 &&
            (p[plen] == '\0' || isspace((unsigned char)p[plen]))) {
            return true;
        }
    }
    return false;
}

int
coding_exec_policy_validate_rules_file(const char* path,
                                       size_t*     out_rules,
                                       size_t*     out_passed,
                                       size_t*     out_failed,
                                       char*       err_buf,
                                       size_t      err_cap)
{
    if (out_rules) *out_rules = 0;
    if (out_passed) *out_passed = 0;
    if (out_failed) *out_failed = 0;
    if (err_buf && err_cap > 0) err_buf[0] = '\0';
    if (!path || !path[0]) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "rules file path is empty");
        return -1;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "cannot open rules file: %s", path);
        return -1;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        st.st_size > 512 * 1024) {
        fclose(fp);
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "invalid or oversized rules file: %s", path);
        return -1;
    }
    char* buf = (char*)malloc((size_t)st.st_size + 1);
    if (!buf) {
        fclose(fp);
        return -1;
    }
    size_t nread = fread(buf, 1, (size_t)st.st_size, fp);
    fclose(fp);
    buf[nread] = '\0';

    size_t      rules_cnt = 0;
    size_t      passed = 0;
    size_t      failed = 0;
    const char* p = buf;
    while (*p) {
        rules_skip_ws_and_comments(&p);
        if (!*p) {
            break;
        }
        if (strncmp(p, "prefix_rule", 11) == 0 &&
            !(isalnum((unsigned char)p[11]) || p[11] == '_')) {
            p += 11;
            rules_skip_ws_and_comments(&p);
            if (*p != '(') {
                failed++;
                if (err_buf && err_cap > 0 && !err_buf[0]) {
                    snprintf(err_buf, err_cap, "expected '(' after prefix_rule in %s", path);
                }
                continue;
            }
            p++;
            char                  combos[32][128];
            size_t                combo_count = 0;
            ai_exec_rule_action_t action = AI_EXEC_RULE_NONE;
            char                  match_cmds[32][256];
            size_t                match_cnt = 0;
            char                  not_match_cmds[32][256];
            size_t                not_match_cnt = 0;

            while (*p) {
                rules_skip_ws_and_comments(&p);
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
                rules_skip_ws_and_comments(&p);
                if (*p != '=') {
                    continue;
                }
                p++;
                rules_skip_ws_and_comments(&p);

                if (strcmp(key, "pattern") == 0 && *p == '[') {
                    p++;
                    combo_count = 1;
                    combos[0][0] = '\0';
                    while (*p) {
                        rules_skip_ws_and_comments(&p);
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
                                rules_skip_ws_and_comments(&p);
                                if (*p == ']') {
                                    p++;
                                    break;
                                }
                                if (*p == ',') {
                                    p++;
                                    continue;
                                }
                                char s[64] = {0};
                                if (!rules_parse_quoted_string(&p, s, sizeof(s))) {
                                    break;
                                }
                                if (s[0] && alt_cnt < 16) {
                                    snprintf(alts[alt_cnt++], sizeof(alts[0]), "%s", s);
                                }
                            }
                        } else if (*p == '"' || *p == '\'') {
                            char s[64] = {0};
                            if (rules_parse_quoted_string(&p, s, sizeof(s)) && s[0]) {
                                snprintf(alts[alt_cnt++], sizeof(alts[0]), "%s", s);
                            }
                        } else {
                            break;
                        }
                        if (alt_cnt == 0) {
                            continue;
                        }
                        char   next_combos[32][128];
                        size_t next_cnt = 0;
                        for (size_t ci = 0; ci < combo_count && next_cnt < 32; ci++) {
                            size_t clen = strnlen(combos[ci], sizeof(combos[0]) - 1);
                            for (size_t ai = 0; ai < alt_cnt && next_cnt < 32; ai++) {
                                size_t alen = strnlen(alts[ai], sizeof(alts[0]) - 1);
                                char*  dst = next_combos[next_cnt++];
                                size_t dpos = 0;
                                if (clen > 0) {
                                    size_t copy_c = clen < sizeof(next_combos[0]) - 1 ? clen : sizeof(next_combos[0]) - 1;
                                    memcpy(dst, combos[ci], copy_c);
                                    dpos = copy_c;
                                    if (dpos + 1 < sizeof(next_combos[0])) {
                                        dst[dpos++] = ' ';
                                    }
                                }
                                size_t rem = (dpos + 1 < sizeof(next_combos[0])) ? (sizeof(next_combos[0]) - 1 - dpos) : 0;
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
                } else if (strcmp(key, "decision") == 0) {
                    char dec[32] = {0};
                    if (rules_parse_quoted_string(&p, dec, sizeof(dec))) {
                        if (strcasecmp(dec, "allow") == 0) action = AI_EXEC_RULE_ALLOW;
                        else if (strcasecmp(dec, "prompt") == 0) action = AI_EXEC_RULE_PROMPT;
                        else if (strcasecmp(dec, "forbidden") == 0 || strcasecmp(dec, "forbid") == 0) action = AI_EXEC_RULE_FORBID;
                    }
                } else if (strcmp(key, "match") == 0 && *p == '[') {
                    match_cnt = rules_parse_example_list(&p, match_cmds, 32);
                } else if (strcmp(key, "not_match") == 0 && *p == '[') {
                    not_match_cnt = rules_parse_example_list(&p, not_match_cmds, 32);
                } else if (*p == '[') {
                    rules_skip_balanced_brackets(&p);
                } else if (*p == '"' || *p == '\'') {
                    char dummy[8];
                    (void)rules_parse_quoted_string(&p, dummy, sizeof(dummy));
                }
            }

            if (action == AI_EXEC_RULE_NONE || combo_count == 0 || !combos[0][0]) {
                failed++;
                if (err_buf && err_cap > 0 && !err_buf[0]) {
                    snprintf(err_buf, err_cap, "invalid prefix_rule (missing pattern or decision) in %s", path);
                }
                continue;
            }
            rules_cnt++;
            for (size_t mi = 0; mi < match_cnt; mi++) {
                if (rule_combos_match_command(combos, combo_count, match_cmds[mi])) {
                    passed++;
                } else {
                    failed++;
                    if (err_buf && err_cap > 0 && !err_buf[0]) {
                        snprintf(err_buf,
                                 err_cap,
                                 "match failed in %s: '%s' did not match rule '%s'",
                                 path,
                                 match_cmds[mi],
                                 combos[0]);
                    }
                }
            }
            for (size_t ni = 0; ni < not_match_cnt; ni++) {
                if (!rule_combos_match_command(combos, combo_count, not_match_cmds[ni])) {
                    passed++;
                } else {
                    failed++;
                    if (err_buf && err_cap > 0 && !err_buf[0]) {
                        snprintf(err_buf,
                                 err_cap,
                                 "not_match failed in %s: '%s' unexpectedly matched rule '%s'",
                                 path,
                                 not_match_cmds[ni],
                                 combos[0]);
                    }
                }
            }
            continue;
        }
        while (*p && *p != '\n') {
            p++;
        }
    }
    free(buf);
    if (out_rules) *out_rules = rules_cnt;
    if (out_passed) *out_passed = passed;
    if (out_failed) *out_failed = failed;
    return (failed == 0) ? 0 : -1;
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
    char*  names[64];
    size_t nfiles = 0;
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

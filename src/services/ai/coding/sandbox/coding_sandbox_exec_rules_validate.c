#include "services/ai/coding/sandbox/coding_sandbox_exec_policy_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char combos[32][128];
    char match_cmds[32][256];
    char not_match_cmds[32][256];
} rules_validate_scratch_t;

static size_t
rules_parse_example_list(const char** pp, char out_cmds[][256], size_t max_cmds)
{
    size_t      cnt = 0;
    const char* p = *pp;
    if (*p != '[') {
        return 0;
    }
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
        if (*p == '"' || *p == '\'') {
            char cmd[256] = {0};
            if (!coding_exec_rules_parse_quoted_string(&p, cmd, sizeof(cmd))) {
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
                coding_exec_rules_skip_ws_and_comments(&p);
                if (*p == ']') {
                    p++;
                    break;
                }
                if (*p == ',') {
                    p++;
                    continue;
                }
                char tok[128] = {0};
                if (!coding_exec_rules_parse_quoted_string(&p, tok, sizeof(tok))) {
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
    char norm[512];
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
    if (out_rules) {
        *out_rules = 0;
    }
    if (out_passed) {
        *out_passed = 0;
    }
    if (out_failed) {
        *out_failed = 0;
    }
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    char* buf = coding_exec_rules_read_file_text(path, true, err_buf, err_cap);
    if (!buf) {
        return -1;
    }
    rules_validate_scratch_t* sc = (rules_validate_scratch_t*)calloc(1, sizeof(*sc));
    if (!sc) {
        free(buf);
        return -1;
    }

    size_t      rules_cnt = 0;
    size_t      passed = 0;
    size_t      failed = 0;
    const char* p = buf;
    while (*p) {
        coding_exec_rules_skip_ws_and_comments(&p);
        if (!*p) {
            break;
        }
        if (strncmp(p, "prefix_rule", 11) == 0 &&
            !(isalnum((unsigned char)p[11]) || p[11] == '_')) {
            p += 11;
            coding_exec_rules_skip_ws_and_comments(&p);
            if (*p != '(') {
                failed++;
                if (err_buf && err_cap > 0 && !err_buf[0]) {
                    snprintf(err_buf, err_cap, "expected '(' after prefix_rule in %s", path);
                }
                continue;
            }
            p++;
            memset(sc, 0, sizeof(*sc));
            size_t                combo_count = 0;
            ai_exec_rule_action_t action = AI_EXEC_RULE_NONE;
            size_t                match_cnt = 0;
            size_t                not_match_cnt = 0;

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
                    combo_count = coding_exec_rules_parse_pattern_combos(&p, sc->combos, 32);
                } else if (strcmp(key, "decision") == 0) {
                    ai_exec_rule_action_t parsed = coding_exec_rules_parse_decision(&p);
                    if (parsed != AI_EXEC_RULE_NONE) {
                        action = parsed;
                    }
                } else if (strcmp(key, "match") == 0 && *p == '[') {
                    match_cnt = rules_parse_example_list(&p, sc->match_cmds, 32);
                } else if (strcmp(key, "not_match") == 0 && *p == '[') {
                    not_match_cnt = rules_parse_example_list(&p, sc->not_match_cmds, 32);
                } else if (*p == '[') {
                    coding_exec_rules_skip_balanced_brackets(&p);
                } else if (*p == '"' || *p == '\'') {
                    char dummy[8];
                    (void)coding_exec_rules_parse_quoted_string(&p, dummy, sizeof(dummy));
                }
            }

            if (action == AI_EXEC_RULE_NONE || combo_count == 0 || !sc->combos[0][0]) {
                failed++;
                if (err_buf && err_cap > 0 && !err_buf[0]) {
                    snprintf(err_buf,
                             err_cap,
                             "invalid prefix_rule (missing pattern or decision) in %s",
                             path);
                }
                continue;
            }
            rules_cnt++;
            for (size_t mi = 0; mi < match_cnt; mi++) {
                if (rule_combos_match_command(sc->combos, combo_count, sc->match_cmds[mi])) {
                    passed++;
                } else {
                    failed++;
                    if (err_buf && err_cap > 0 && !err_buf[0]) {
                        snprintf(err_buf,
                                 err_cap,
                                 "match failed in %s: '%s' did not match rule '%s'",
                                 path,
                                 sc->match_cmds[mi],
                                 sc->combos[0]);
                    }
                }
            }
            for (size_t ni = 0; ni < not_match_cnt; ni++) {
                if (!rule_combos_match_command(sc->combos, combo_count, sc->not_match_cmds[ni])) {
                    passed++;
                } else {
                    failed++;
                    if (err_buf && err_cap > 0 && !err_buf[0]) {
                        snprintf(err_buf,
                                 err_cap,
                                 "not_match failed in %s: '%s' unexpectedly matched rule '%s'",
                                 path,
                                 sc->not_match_cmds[ni],
                                 sc->combos[0]);
                    }
                }
            }
            continue;
        }
        while (*p && *p != '\n') {
            p++;
        }
    }
    free(sc);
    free(buf);
    if (out_rules) {
        *out_rules = rules_cnt;
    }
    if (out_passed) {
        *out_passed = passed;
    }
    if (out_failed) {
        *out_failed = failed;
    }
    return (failed == 0) ? 0 : -1;
}

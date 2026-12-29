#include "services/ai/coding/sandbox/coding_sandbox_exec_policy_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox_exec_shell_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Command-substitution scanner for the exec-policy rule engine. Extracted
 * from coding_sandbox_exec_policy.c to keep the matching engine within the
 * 500-line translation-unit budget (AGENTS.md §3). All entry points are
 * called with the rules lock held by coding_exec_policy_match_rule_ex; the
 * recursion depth is bounded by the SCAN_MAX_DEPTH guard below. */

#define SCAN_MAX_DEPTH 4

ai_exec_rule_action_t
th_exec_scan_cmd_substitutions(const char* cmd, char* out_just, size_t just_cap, int depth)
{
    if (!cmd || depth >= SCAN_MAX_DEPTH) {
        return AI_EXEC_RULE_NONE;
    }
    ai_exec_rule_action_t worst = AI_EXEC_RULE_NONE;
    bool                  in_squote = false;
    bool                  in_dquote = false;
    for (const char* p = cmd; *p; p++) {
        if (*p == '\\' && !in_squote && p[1]) {
            p++;
            continue;
        }
        if (*p == '\'' && !in_dquote) {
            in_squote = !in_squote;
            continue;
        }
        if (*p == '"' && !in_squote) {
            in_dquote = !in_dquote;
            continue;
        }
        if (in_squote) {
            continue;
        }
        const char* sub_start = NULL;
        const char* sub_end = NULL;
        /* Arithmetic evaluation `$(( ... ))` is not a command substitution in
         * POSIX, but bash implements it by recursively re-parsing the body as
         * a full command list, so `echo $((x[$(rm /tmp/x)]))` really runs the
         * inner substitution. Treat the body as a nested command context and
         * scan it recursively instead of skipping the whole construct. */
        bool is_arith = false;
        if (p[0] == '$' && p[1] == '(' && p[2] == '(') {
            is_arith = true;
            sub_start = p + 3;
            int         nest = 1;
            const char* q = sub_start;
            char        sq = 0;
            while (*q && nest > 0) {
                if (*q == '\\' && sq != '\'' && q[1]) { q += 2; continue; }
                if (sq) { if (*q == sq) sq = 0; q++; continue; }
                if (*q == '\'' || *q == '"') { sq = *q++; continue; }
                if (q[0] == '$' && q[1] == '(' && q[2] == '(') { nest++; q += 3; continue; }
                if (q[0] == '$' && q[1] == '(') { nest++; q += 2; continue; }
                if (*q == '(') { nest++; q++; continue; }
                if (q[0] == ')' && q[1] == ')') {
                    nest--;
                    q += 2;
                    if (nest == 0) break;
                    continue;
                }
                if (*q == ')') { nest--; if (nest == 0) break; }
                q++;
            }
            if (nest == 0) {
                sub_end = q - 2; /* exclude the trailing `))` */
                if (sub_end < sub_start) sub_end = sub_start;
            }
        } else if (p[0] == '$' && p[1] == '(' && p[2] != '(') {
            sub_start = p + 2;
            int         nest = 1;
            const char* q = sub_start;
            char        sq = 0;
            while (*q && nest > 0) {
                if (*q == '\\' && sq != '\'' && q[1]) { q += 2; continue; }
                if (sq) { if (*q == sq) sq = 0; q++; continue; }
                if (*q == '\'' || *q == '"') { sq = *q++; continue; }
                if (q[0] == '$' && q[1] == '(') { nest++; q += 2; continue; }
                if (*q == '(') { nest++; q++; continue; }
                if (*q == ')') { nest--; if (nest == 0) break; }
                q++;
            }
            if (nest == 0) {
                sub_end = q;
            }
        } else if (*p == '`') {
            sub_start = p + 1;
            const char* q = sub_start;
            while (*q && *q != '`') {
                if (*q == '\\' && q[1]) { q += 2; continue; }
                q++;
            }
            if (*q == '`') {
                sub_end = q;
            }
        }
        if (sub_start && sub_end && sub_end > sub_start) {
            size_t slen = (size_t)(sub_end - sub_start);
            char*  inner = (char*)malloc(slen + 1);
            if (inner) {
                memcpy(inner, sub_start, slen);
                inner[slen] = '\0';
                char                  ij[160] = {0};
                ai_exec_rule_action_t act =
                    match_segments_depth_locked(inner, ij, sizeof(ij), depth + 1, false);
                /* The arithmetic body is an expression, not a command list:
                 * first find any nested substitution inside it (the body scan
                 * skipped `$((`/`$(...))` as opaque regions); each nested
                 * substitution is re-matched as a command, and a bare word
                 * match must not escalate the verdict. */
                if (is_arith) {
                    ai_exec_rule_action_t sub_worst = AI_EXEC_RULE_NONE;
                    for (const char* r = inner; *r; r++) {
                        if (!((r[0] == '$' && r[1] == '(') || *r == '`')) continue;
                        char                  rj[160] = {0};
                        ai_exec_rule_action_t ract = th_exec_scan_cmd_substitutions(
                            r, rj, sizeof(rj), depth + 1);
                        if (ract == AI_EXEC_RULE_FORBID) {
                            act = AI_EXEC_RULE_FORBID;
                            if (rj[0]) snprintf(ij, sizeof(ij), "%s", rj);
                            break;
                        }
                        if (ract == AI_EXEC_RULE_PROMPT && sub_worst < AI_EXEC_RULE_PROMPT) {
                            sub_worst = AI_EXEC_RULE_PROMPT;
                        }
                    }
                    if (sub_worst == AI_EXEC_RULE_PROMPT && act < AI_EXEC_RULE_PROMPT) {
                        act = AI_EXEC_RULE_PROMPT;
                    }
                }
                free(inner);
                if (act == AI_EXEC_RULE_FORBID) {
                    if (out_just && just_cap > 0) snprintf(out_just, just_cap, "%s", ij);
                    return AI_EXEC_RULE_FORBID;
                }
                if (act == AI_EXEC_RULE_PROMPT && worst < AI_EXEC_RULE_PROMPT) {
                    worst = AI_EXEC_RULE_PROMPT;
                    if (out_just && just_cap > 0) snprintf(out_just, just_cap, "%s", ij);
                }
            }
            p = sub_end;
        }
    }
    return worst;
}
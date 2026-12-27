/**
 * @file path_gate_bash.c
 * @brief Bash workspace gate (P1-3): force confirmation for shell `rm`
 *        targets that are outside the workspace or cannot be resolved safely.
 *        Complements (never weakens) the bwrap/Landlock sandbox.
 */
#include "services/ai/policy/path_gate.h"
#include "services/ai/policy/path_gate_priv.h"

#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/**
 * Classify a single rm target against the workspace.
 * Sets *unresolved=true when the target cannot be resolved deterministically
 * (shell expansion, relative-after-relative-cd, or uncanonicalizable).
 * Returns true when the target is provably outside the workspace.
 */
static bool
pg_bash_target_outside(const char* ws_canon,
                       const char* base,
                       bool        base_absolute,
                       const char* target,
                       bool*       unresolved)
{
    *unresolved = false;
    if (!target || !target[0]) {
        return false;
    }
    if (strpbrk(target, "$`") != NULL || strstr(target, "$(") != NULL) {
        *unresolved = true;
        return false;
    }
    char joined[PATH_MAX];
    if (target[0] == '/') {
        snprintf(joined, sizeof(joined), "%s", target);
    } else {
        if (!base_absolute) {
            *unresolved = true; /* relative target after a relative cd: fail-closed */
            return false;
        }
        if (snprintf(joined, sizeof(joined), "%s/%s", base, target) >= (int)sizeof(joined)) {
            *unresolved = true;
            return false;
        }
    }
    char canon[PATH_MAX];
    if (!pg_canonicalize(joined, canon, sizeof(canon))) {
        *unresolved = true;
        return false;
    }
    return !pg_path_under(canon, ws_canon);
}

bool
pg_gate_bash(const char* ws_canon, const char* cmd, ai_path_gate_result_t* res)
{
    if (!cmd || !cmd[0] || !res) {
        return false;
    }
    res->type = AI_PATH_GATE_NONE;
    res->force_confirmation = false;
    res->reason[0] = '\0';

    char base[PATH_MAX];
    snprintf(base, sizeof(base), "%s", ws_canon);
    bool base_absolute = true;

    /* Walk the command, splitting on ; & | \n. Track `cd` base and `rm` targets. */
    const char* p = cmd;
    while (*p) {
        const char* seg = p;
        while (*p && *p != ';' && *p != '&' && *p != '|' && *p != '\n') {
            p++;
        }
        char seg_buf[PATH_MAX];
        size_t seg_len = (size_t)(p - seg);
        if (seg_len >= sizeof(seg_buf)) {
            seg_len = sizeof(seg_buf) - 1;
        }
        memcpy(seg_buf, seg, seg_len);
        seg_buf[seg_len] = '\0';
        while (*p == ';' || *p == '&' || *p == '|' || *p == '\n') {
            p++;
        }

        char* tokens[64];
        int   nt = 0;
        char* save = NULL;
        for (char* tok = strtok_r(seg_buf, " \t", &save); tok && nt < 64;
             tok = strtok_r(NULL, " \t", &save)) {
            tokens[nt++] = tok;
        }
        if (nt == 0) {
            continue;
        }
        if (strcmp(tokens[0], "cd") == 0 && nt >= 2) {
            if (tokens[1][0] == '/') {
                snprintf(base, sizeof(base), "%s", tokens[1]);
                base_absolute = true;
            } else {
                base_absolute = false; /* relative cd: rm targets become unresolvable */
            }
            continue;
        }
        bool is_rm = (strcmp(tokens[0], "rm") == 0 || strcmp(tokens[0], "/bin/rm") == 0 ||
                      strcmp(tokens[0], "/usr/bin/rm") == 0);
        if (!is_rm) {
            continue;
        }
        for (int i = 1; i < nt; i++) {
            const char* t = tokens[i];
            if (t[0] == '-') {
                continue; /* flags like -r, -rf, --force */
            }
            /* Sensitive target (any location): prompt EVERY time, never
             * remembered — mirrors the write gate's sensitive rule. */
            if (pg_is_sensitive_path(t)) {
                res->type = AI_PATH_GATE_BASH_SENSITIVE;
                res->risk = AI_RISK_CRITICAL;
                res->force_confirmation = true;
                snprintf(res->reason, sizeof(res->reason),
                         "shell delete targets a sensitive/secret path: %.150s", t);
                return true;
            }
            bool   unresolved = false;
            bool outside = pg_bash_target_outside(ws_canon, base, base_absolute, t, &unresolved);
            if (unresolved) {
                res->type = AI_PATH_GATE_BASH_UNRESOLVED;
                res->risk = AI_RISK_HIGH;
                res->force_confirmation = true;
                snprintf(res->reason, sizeof(res->reason),
                         "shell delete target cannot be resolved safely (fail-closed): %.150s", t);
                return true;
            }
            if (outside) {
                res->type = AI_PATH_GATE_BASH_OUTSIDE;
                res->risk = AI_RISK_HIGH;
                res->force_confirmation = true;
                snprintf(res->reason, sizeof(res->reason),
                         "shell delete target is outside the workspace: %.150s", t);
                return true;
            }
        }
    }
    return false;
}

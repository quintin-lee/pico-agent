/**
 * @file path_gate_bash.c
 * @brief Bash workspace gate (P1-3): force confirmation for destructive shell
 *        operations (rm/rmdir/unlink/mv/cp/shred/truncate/dd and redirect writes)
 *        whose targets are outside the workspace or cannot be resolved safely.
 *        Complements (never weakens) the bwrap/Landlock sandbox.
 */
#include "services/ai/policy/path_gate.h"
#include "services/ai/policy/path_gate_priv.h"
#include "services/ai/policy/path_gate_bash_priv.h"

#include <ctype.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Classify a single target against the workspace.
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

static bool
pg_has_dynamic(const char* t)
{
    return t && (strchr(t, '$') != NULL || strchr(t, '`') != NULL);
}

static bool
pg_is_noop_redirect(const char* t)
{
    return t && (t[0] == '&' || strcmp(t, "/dev/null") == 0 || strcmp(t, "/dev/stdout") == 0 ||
                 strcmp(t, "/dev/stderr") == 0);
}

static bool
pg_is_test_construct(const char* eff)
{
    return eff && (strcmp(eff, "[[") == 0 || strcmp(eff, "[") == 0 || strcmp(eff, "((") == 0 ||
                   strcmp(eff, "test") == 0);
}

static void
pg_fire(ai_path_gate_result_t* res,
        ai_path_gate_type_t     type,
        ai_risk_level_t         risk,
        const char*             reason)
{
    res->type = type;
    res->risk = risk;
    res->force_confirmation = true;
    snprintf(res->reason, sizeof(res->reason), "%.*s",
             (int)(sizeof(res->reason) - 1), reason ? reason : "");
}

static bool
pg_check_target(const char*            ws_canon,
                const char*            base,
                bool                   base_absolute,
                const char*            target,
                const char*            kind,
                ai_path_gate_result_t* res)
{
    if (pg_is_sensitive_path(target)) {
        char reason[256];
        snprintf(reason, sizeof(reason),
                 "shell %s targets a sensitive/secret path: %.150s", kind, target);
        pg_fire(res, AI_PATH_GATE_BASH_SENSITIVE, AI_RISK_CRITICAL, reason);
        return true;
    }
    bool unresolved = false;
    bool outside = pg_bash_target_outside(ws_canon, base, base_absolute, target, &unresolved);
    if (unresolved) {
        char reason[256];
        snprintf(reason, sizeof(reason),
                 "shell %s target cannot be resolved safely (fail-closed): %.150s", kind, target);
        pg_fire(res, AI_PATH_GATE_BASH_UNRESOLVED, AI_RISK_HIGH, reason);
        return true;
    }
    if (outside) {
        char reason[256];
        snprintf(reason, sizeof(reason),
                 "shell %s target is outside the workspace: %.150s", kind, target);
        pg_fire(res, AI_PATH_GATE_BASH_OUTSIDE, AI_RISK_HIGH, reason);
        return true;
    }
    return false;
}

static bool
pg_check_redirects(const pg_toklist_t*   toks,
                   const char*           ws_canon,
                   const char*           base,
                   bool                  base_absolute,
                   ai_path_gate_result_t* res)
{
    for (int i = 0; i < toks->count; i++) {
        const char* t = toks->items[i];
        if (strcmp(t, ">") != 0 && strcmp(t, ">>") != 0) {
            continue;
        }
        if (i + 1 >= toks->count) {
            continue;
        }
        char clean[4096];
        pg_strip_quotes_copy(toks->items[i + 1], clean, sizeof(clean));
        i++;
        if (pg_has_dynamic(clean)) {
            pg_fire(res, AI_PATH_GATE_BASH_UNRESOLVED, AI_RISK_HIGH,
                    "shell redirect target cannot be resolved safely (fail-closed)");
            return true;
        }
        if (pg_is_noop_redirect(clean) || !clean[0]) {
            continue;
        }
        if (pg_check_target(ws_canon, base, base_absolute, clean, "redirect", res)) {
            return true;
        }
    }
    return false;
}

static void
pg_add_target(char targets[][4096], int* tn, int cap, const char* t)
{
    if (*tn < cap && t && t[0]) {
        snprintf(targets[(*tn)++], sizeof(targets[0]), "%.*s",
                 (int)(sizeof(targets[0]) - 1), t);
    }
}

static bool
pg_collect_targets(const char*             eff,
                   const pg_toklist_t*     toks,
                   int                     ci,
                   char                    targets[][4096],
                   int*                    tn,
                   bool*                   out_unres)
{
    *out_unres = false;
    if (strcmp(eff, "dd") == 0) {
        for (int i = ci + 1; i < toks->count; i++) {
            char clean[4096];
            pg_strip_quotes_copy(toks->items[i], clean, sizeof(clean));
            if (strncmp(clean, "of=", 3) == 0) {
                const char* of = clean + 3;
                if (pg_has_dynamic(of)) {
                    *out_unres = true;
                } else {
                    pg_add_target(targets, tn, 64, of);
                }
                break;
            }
        }
        return true;
    }
    bool has_td = false;
    char td[4096] = {0};
    char positionals[64][4096];
    int  pn = 0;
    for (int i = ci + 1; i < toks->count; i++) {
        const char* raw = toks->items[i];
        if (strcmp(raw, ">") == 0 || strcmp(raw, ">>") == 0 || strcmp(raw, "<") == 0) {
            break;
        }
        char a[4096];
        pg_strip_quotes_copy(raw, a, sizeof(a));
        if (strcmp(a, "-t") == 0 || strcmp(a, "--target-directory") == 0) {
            if (i + 1 < toks->count) {
                char v[4096];
                pg_strip_quotes_copy(toks->items[++i], v, sizeof(v));
                if (pg_has_dynamic(v)) {
                    *out_unres = true;
                } else if (v[0]) {
                    snprintf(td, sizeof(td), "%s", v);
                    has_td = true;
                }
            }
            continue;
        }
        if (strncmp(a, "--target-directory=", 19) == 0) {
            const char* v = a + 19;
            if (pg_has_dynamic(v)) {
                *out_unres = true;
            } else if (v[0]) {
                snprintf(td, sizeof(td), "%s", v);
                has_td = true;
            }
            continue;
        }
        if (a[0] == '-' && a[1] == 't' && a[2]) {
            const char* v = a + 2;
            if (pg_has_dynamic(v)) {
                *out_unres = true;
            } else {
                snprintf(td, sizeof(td), "%s", v);
                has_td = true;
            }
            continue;
        }
        if (a[0] == '-') {
            continue;
        }
        if (pg_has_dynamic(a)) {
            *out_unres = true;
            continue;
        }
        if (a[0] && pn < 64) {
            snprintf(positionals[pn++], 4096, "%s", a);
        }
    }
    if (*out_unres) {
        return false;
    }
    if (strcmp(eff, "cp") == 0) {
        if (has_td) {
            pg_add_target(targets, tn, 64, td);
        } else if (pn > 0) {
            pg_add_target(targets, tn, 64, positionals[pn - 1]);
        }
    } else if (strcmp(eff, "mv") == 0) {
        if (has_td) {
            for (int i = 0; i < pn; i++) {
                pg_add_target(targets, tn, 63, positionals[i]);
            }
            pg_add_target(targets, tn, 64, td);
        } else if (pn >= 2) {
            for (int i = 0; i < pn - 1; i++) {
                pg_add_target(targets, tn, 63, positionals[i]);
            }
            pg_add_target(targets, tn, 64, positionals[pn - 1]);
        } else if (pn == 1) {
            pg_add_target(targets, tn, 64, positionals[0]);
        }
    } else {
        for (int i = 0; i < pn; i++) {
            pg_add_target(targets, tn, 63, positionals[i]);
        }
        if (has_td) {
            pg_add_target(targets, tn, 64, td);
        }
    }
    return true;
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

    char** segs = NULL;
    int    nseg = pg_split_segments(cmd, &segs, &nseg);
    char   base[PATH_MAX];
    snprintf(base, sizeof(base), "%s", ws_canon);
    bool base_absolute = true;
    bool hit = false;
    static const char* const k_destructive[] = {
        "rm", "rmdir", "unlink", "mv", "cp", "shred", "truncate", "dd"};

    for (int si = 0; si < nseg && !hit; si++) {
        pg_toklist_t toks = {0};
        pg_tokenize_segment(segs[si], &toks);
        if (toks.count == 0) {
            pg_toklist_free(&toks);
            continue;
        }
        char eff[256] = {0};
        int  ci = pg_effective_index(&toks);
        if (ci >= 0) {
            pg_command_word(toks.items[ci], eff, sizeof(eff));
        }
        if (!pg_is_test_construct(eff[0] ? eff : NULL) &&
            pg_check_redirects(&toks, ws_canon, base, base_absolute, res)) {
            hit = true;
            pg_toklist_free(&toks);
            break;
        }
        if (ci < 0) {
            pg_toklist_free(&toks);
            continue;
        }
        if (strcmp(eff, "cd") == 0) {
            if (ci + 1 < toks.count) {
                char target[PATH_MAX];
                pg_strip_quotes_copy(toks.items[ci + 1], target, sizeof(target));
                if (pg_has_dynamic(target)) {
                    base_absolute = false;
                } else if (target[0] == '/') {
                    snprintf(base, sizeof(base), "%s", target);
                    base_absolute = true;
                } else {
                    base_absolute = false;
                }
            }
            pg_toklist_free(&toks);
            continue;
        }
        bool is_destructive = false;
        for (size_t di = 0; di < sizeof(k_destructive) / sizeof(k_destructive[0]); di++) {
            if (strcmp(eff, k_destructive[di]) == 0) {
                is_destructive = true;
                break;
            }
        }
        if (!is_destructive) {
            pg_toklist_free(&toks);
            continue;
        }
        char targets[64][4096];
        int  tn = 0;
        bool unres = false;
        bool valid = pg_collect_targets(eff, &toks, ci, targets, &tn, &unres);
        pg_toklist_free(&toks);
        if (!valid || unres) {
            char reason[512];
            snprintf(reason, sizeof(reason),
                     "shell %.100s target cannot be resolved safely (fail-closed)", eff);
            pg_fire(res, AI_PATH_GATE_BASH_UNRESOLVED, AI_RISK_HIGH, reason);
            hit = true;
            break;
        }
        for (int ti = 0; ti < tn && !hit; ti++) {
            bool cwd_dep = !(targets[ti][0] == '/' || targets[ti][0] == '~');
            if (cwd_dep && !base_absolute) {
                char reason[512];
                snprintf(reason, sizeof(reason),
                         "shell %.100s target cannot be resolved safely (fail-closed): %.150s", eff,
                         targets[ti]);
                pg_fire(res, AI_PATH_GATE_BASH_UNRESOLVED, AI_RISK_HIGH, reason);
                hit = true;
                break;
            }
            if (pg_check_target(ws_canon, base, base_absolute, targets[ti], eff, res)) {
                hit = true;
            }
        }
    }
    for (int i = 0; i < nseg; i++) {
        free(segs[i]);
    }
    free(segs);
    return hit;
}

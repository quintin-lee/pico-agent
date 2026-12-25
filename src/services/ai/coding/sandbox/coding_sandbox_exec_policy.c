#include "services/ai/coding/sandbox/coding_sandbox_exec_policy_priv.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------- exec-policy rules store + engine ------------- */

static pthread_mutex_t       s_exec_rules_lock = PTHREAD_MUTEX_INITIALIZER;
static ai_exec_policy_rule_t s_exec_rules[AI_MAX_EXEC_POLICY_RULES];
static size_t                s_exec_rules_count = 0;

void
coding_exec_policy_set_rules(const ai_exec_policy_rule_t* rules, size_t count)
{
    pthread_mutex_lock(&s_exec_rules_lock);
    s_exec_rules_count = 0;
    if (rules && count > 0) {
        size_t n = count < AI_MAX_EXEC_POLICY_RULES ? count : AI_MAX_EXEC_POLICY_RULES;
        for (size_t i = 0; i < n; i++) {
            if (rules[i].prefix[0] && rules[i].action != AI_EXEC_RULE_NONE) {
                s_exec_rules[s_exec_rules_count++] = rules[i];
            }
        }
    }
    pthread_mutex_unlock(&s_exec_rules_lock);
}

void
coding_exec_policy_clear_rules(void)
{
    pthread_mutex_lock(&s_exec_rules_lock);
    s_exec_rules_count = 0;
    pthread_mutex_unlock(&s_exec_rules_lock);
}

size_t
coding_exec_policy_get_rules(ai_exec_policy_rule_t* out, size_t max_rules)
{
    if (!out || max_rules == 0) {
        return 0;
    }
    pthread_mutex_lock(&s_exec_rules_lock);
    size_t n = s_exec_rules_count < max_rules ? s_exec_rules_count : max_rules;
    if (n > 0) {
        memcpy(out, s_exec_rules, n * sizeof(ai_exec_policy_rule_t));
    }
    pthread_mutex_unlock(&s_exec_rules_lock);
    return n;
}

static ai_exec_rule_action_t
match_raw_segment_locked(const char* seg, char* out_just, size_t just_cap)
{
    char norm[512];
    coding_sandbox_exec_normalize_segment_tokens(seg, norm, sizeof(norm));
    if (!norm[0]) {
        coding_sandbox_exec_normalize_leading_binary(seg, norm, sizeof(norm));
    }
    const char* p = norm[0] ? norm : coding_exec_policy_skip_leading_env_assignments(seg);
    if (!p || !p[0]) {
        return AI_EXEC_RULE_NONE;
    }
    ai_exec_rule_action_t best_action = AI_EXEC_RULE_NONE;
    size_t                best_len = 0;
    const char*           best_just = NULL;
    for (size_t i = 0; i < s_exec_rules_count; i++) {
        const char* pfx = s_exec_rules[i].prefix;
        size_t      plen = strlen(pfx);
        if (plen == 0) {
            continue;
        }
        if (strncmp(p, pfx, plen) == 0 &&
            (p[plen] == '\0' || isspace((unsigned char)p[plen]))) {
            ai_exec_rule_action_t act = s_exec_rules[i].action;
            if (act > best_action || (act == best_action && plen > best_len)) {
                best_action = act;
                best_len = plen;
                best_just = s_exec_rules[i].justification;
            }
        }
    }
    if (out_just && just_cap > 0) {
        if (best_action != AI_EXEC_RULE_NONE && best_just && best_just[0]) {
            snprintf(out_just, just_cap, "%s", best_just);
        } else {
            out_just[0] = '\0';
        }
    }
    return best_action;
}

static ai_exec_rule_action_t scan_cmd_substitutions_locked(const char* cmd, char* out_just, size_t just_cap, int depth);
static ai_exec_rule_action_t match_single_segment_depth_locked(const char* seg, char* out_just, size_t just_cap, int depth);

static ai_exec_rule_action_t
match_segments_depth_locked(const char* cmd, char* out_just, size_t just_cap, int depth, bool allow_all_allow)
{
    bool        saw = false, all_allow = true, any_prompt = false;
    char        prompt_just[160] = {0}, allow_just[160] = {0}, quote = 0;
    const char* q = cmd;
    const char* start = cmd;
    for (;;) {
        bool   at_end = (*q == '\0');
        bool   is_sep = false;
        size_t sep_len = 0;
        if (!at_end) {
            if (quote) {
                if (*q == '\\' && quote == '"' && q[1]) { q += 2; continue; }
                if (*q == quote) quote = 0;
                q++;
                continue;
            }
            if (*q == '\\' && q[1]) { q += 2; continue; }
            if (*q == '\'' || *q == '"') { quote = *q++; continue; }
            if (q[0] == '&' && q[1] == '&') { is_sep = true; sep_len = 2; }
            else if (q[0] == '|' && q[1] == '|') { is_sep = true; sep_len = 2; }
            else if (*q == '&' && !(q > cmd && (q[-1] == '>' || q[-1] == '<'))) { is_sep = true; sep_len = 1; }
            else if (*q == ';' || *q == '|' || *q == '\n') { is_sep = true; sep_len = 1; }
        }
        if (at_end || is_sep) {
            size_t      slen = (size_t)(q - start);
            const char* ts = start;
            while (slen > 0 && isspace((unsigned char)*ts)) { ts++; slen--; }
            while (slen > 0 && isspace((unsigned char)ts[slen - 1])) slen--;
            if (slen > 0) {
                char* sbuf = (char*)malloc(slen + 1);
                if (sbuf) {
                    memcpy(sbuf, ts, slen);
                    sbuf[slen] = '\0';
                    char                  sj[160] = {0};
                    ai_exec_rule_action_t sa = match_single_segment_depth_locked(sbuf, sj, sizeof(sj), depth);
                    if (sa != AI_EXEC_RULE_FORBID) {
                        char                  sub_j[160] = {0};
                        ai_exec_rule_action_t sub_a = scan_cmd_substitutions_locked(sbuf, sub_j, sizeof(sub_j), depth);
                        if (sub_a == AI_EXEC_RULE_FORBID) { sa = AI_EXEC_RULE_FORBID; snprintf(sj, sizeof(sj), "%s", sub_j); }
                        else if (sub_a == AI_EXEC_RULE_PROMPT && sa < AI_EXEC_RULE_PROMPT) { sa = AI_EXEC_RULE_PROMPT; snprintf(sj, sizeof(sj), "%s", sub_j); }
                    }
                    free(sbuf);
                    saw = true;
                    if (sa == AI_EXEC_RULE_FORBID) {
                        if (out_just && just_cap > 0) snprintf(out_just, just_cap, "%s", sj);
                        return AI_EXEC_RULE_FORBID;
                    }
                    if (sa == AI_EXEC_RULE_PROMPT) {
                        any_prompt = true;
                        if (!prompt_just[0] && sj[0]) snprintf(prompt_just, sizeof(prompt_just), "%s", sj);
                    }
                    if (sa == AI_EXEC_RULE_ALLOW && !allow_just[0] && sj[0]) snprintf(allow_just, sizeof(allow_just), "%s", sj);
                    if (sa != AI_EXEC_RULE_ALLOW) all_allow = false;
                }
            }
            if (at_end) break;
            q += sep_len;
            start = q;
            continue;
        }
        q++;
    }
    if (any_prompt) {
        if (out_just && just_cap > 0) snprintf(out_just, just_cap, "%s", prompt_just);
        return AI_EXEC_RULE_PROMPT;
    }
    if (allow_all_allow && saw && all_allow) {
        if (out_just && just_cap > 0) snprintf(out_just, just_cap, "%s", allow_just);
        return AI_EXEC_RULE_ALLOW;
    }
    return AI_EXEC_RULE_NONE;
}

static ai_exec_rule_action_t
match_single_segment_depth_locked(const char* seg, char* out_just, size_t just_cap, int depth)
{
    char                  outer_just[160] = {0};
    ai_exec_rule_action_t act = match_raw_segment_locked(seg, outer_just, sizeof(outer_just));
    char                  inner[2048];
    bool                  was_shell_c = false;
    if (depth < 2 &&
        coding_exec_policy_unwrap_shell_wrapper(seg, inner, sizeof(inner), &was_shell_c) &&
        inner[0]) {
        char                  inner_best_just[160] = {0};
        ai_exec_rule_action_t inner_act = match_segments_depth_locked(
            inner, inner_best_just, sizeof(inner_best_just), depth + 1, !was_shell_c);
        if (inner_act == AI_EXEC_RULE_FORBID ||
            (inner_act == AI_EXEC_RULE_PROMPT && act < AI_EXEC_RULE_PROMPT) ||
            (inner_act == AI_EXEC_RULE_ALLOW && act == AI_EXEC_RULE_NONE && !was_shell_c)) {
            act = inner_act;
            if (inner_best_just[0]) snprintf(outer_just, sizeof(outer_just), "%s", inner_best_just);
        }
    }
    if (out_just && just_cap > 0) snprintf(out_just, just_cap, "%s", outer_just);
    return act;
}

static ai_exec_rule_action_t
match_single_segment_locked(const char* seg, char* out_just, size_t just_cap)
{
    return match_single_segment_depth_locked(seg, out_just, just_cap, 0);
}

static ai_exec_rule_action_t
scan_cmd_substitutions_locked(const char* cmd, char* out_just, size_t just_cap, int depth)
{
    if (!cmd || depth >= 4) {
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
        if (p[0] == '$' && p[1] == '(' && p[2] != '(') {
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

ai_exec_rule_action_t
coding_exec_policy_match_rule_ex(const char* command,
                                 char*       out_justification,
                                 size_t      just_cap)
{
    if (out_justification && just_cap > 0) {
        out_justification[0] = '\0';
    }
    if (!command || !command[0]) {
        return AI_EXEC_RULE_NONE;
    }
    bool        saw_segment = false;
    bool        all_allow = true;
    bool        any_prompt = false;
    bool        any_forbid = false;
    char        forbid_just[160] = {0};
    char        prompt_just[160] = {0};
    char        allow_just[160] = {0};
    char        quote = 0;
    const char* p = command;
    const char* seg_start = command;

    pthread_mutex_lock(&s_exec_rules_lock);
    for (;;) {
        bool   at_end = (*p == '\0');
        bool   is_sep = false;
        size_t sep_len = 0;

        if (!at_end) {
            if (quote) {
                if (*p == '\\' && quote == '"' && p[1]) {
                    p += 2;
                    continue;
                }
                if (*p == quote) {
                    quote = 0;
                }
                p++;
                continue;
            }
            if (*p == '\\' && p[1]) {
                p += 2;
                continue;
            }
            if (*p == '\'' || *p == '"') {
                quote = *p++;
                continue;
            }
            if (p[0] == '&' && p[1] == '&') {
                is_sep = true;
                sep_len = 2;
            } else if (p[0] == '|' && p[1] == '|') {
                is_sep = true;
                sep_len = 2;
            } else if (*p == '&' && !(p > command && (p[-1] == '>' || p[-1] == '<'))) {
                is_sep = true;
                sep_len = 1;
            } else if (*p == ';' || *p == '|' || *p == '\n') {
                is_sep = true;
                sep_len = 1;
            }
        }

        if (at_end || is_sep) {
            size_t slen = (size_t)(p - seg_start);
            while (slen > 0 && isspace((unsigned char)seg_start[slen - 1])) {
                slen--;
            }
            const char* ts = seg_start;
            while (slen > 0 && isspace((unsigned char)*ts)) {
                ts++;
                slen--;
            }
            if (slen > 0) {
                char* seg = (char*)malloc(slen + 1);
                if (seg) {
                    memcpy(seg, ts, slen);
                    seg[slen] = '\0';
                    char                  seg_just[160] = {0};
                    ai_exec_rule_action_t act =
                        match_single_segment_locked(seg, seg_just, sizeof(seg_just));
                    if (act != AI_EXEC_RULE_FORBID) {
                        char                  sub_just[160] = {0};
                        ai_exec_rule_action_t sub_act =
                            scan_cmd_substitutions_locked(seg, sub_just, sizeof(sub_just), 0);
                        if (sub_act == AI_EXEC_RULE_FORBID) {
                            act = AI_EXEC_RULE_FORBID;
                            snprintf(seg_just, sizeof(seg_just), "%s", sub_just);
                        } else if (sub_act == AI_EXEC_RULE_PROMPT && act < AI_EXEC_RULE_PROMPT) {
                            act = AI_EXEC_RULE_PROMPT;
                            snprintf(seg_just, sizeof(seg_just), "%s", sub_just);
                        }
                    }
                    free(seg);
                    saw_segment = true;
                    if (act == AI_EXEC_RULE_FORBID) {
                        any_forbid = true;
                        snprintf(forbid_just, sizeof(forbid_just), "%s", seg_just);
                        break;
                    }
                    if (act == AI_EXEC_RULE_PROMPT) {
                        any_prompt = true;
                        if (!prompt_just[0] && seg_just[0]) {
                            snprintf(prompt_just, sizeof(prompt_just), "%s", seg_just);
                        }
                    }
                    if (act == AI_EXEC_RULE_ALLOW && !allow_just[0] && seg_just[0]) {
                        snprintf(allow_just, sizeof(allow_just), "%s", seg_just);
                    }
                    if (act != AI_EXEC_RULE_ALLOW) {
                        all_allow = false;
                    }
                }
            }
            if (at_end) {
                break;
            }
            p += sep_len;
            seg_start = p;
            continue;
        }
        p++;
    }
    pthread_mutex_unlock(&s_exec_rules_lock);

    if (any_forbid) {
        if (out_justification && just_cap > 0) {
            snprintf(out_justification, just_cap, "%s", forbid_just);
        }
        return AI_EXEC_RULE_FORBID;
    }
    if (any_prompt) {
        if (out_justification && just_cap > 0) {
            snprintf(out_justification, just_cap, "%s", prompt_just);
        }
        return AI_EXEC_RULE_PROMPT;
    }
    if (saw_segment && all_allow) {
        if (out_justification && just_cap > 0) {
            snprintf(out_justification, just_cap, "%s", allow_just);
        }
        return AI_EXEC_RULE_ALLOW;
    }
    return AI_EXEC_RULE_NONE;
}

ai_exec_rule_action_t
coding_exec_policy_match_rule(const char* command)
{
    return coding_exec_policy_match_rule_ex(command, NULL, 0);
}

bool
coding_exec_policy_tool_is_forbidden(const char* tool_name, const csilk_json_t* args)
{
    if (!tool_name || !args) {
        return false;
    }
    if (strcmp(tool_name, "shell_exec") == 0 || strcmp(tool_name, "shell_start") == 0 ||
        strcmp(tool_name, "exec_command") == 0 || strcmp(tool_name, "shell") == 0 ||
        strcmp(tool_name, "container.exec") == 0) {
        const char* cmd = csilk_json_get_string(args, "command");
        if (!cmd || !cmd[0]) {
            cmd = csilk_json_get_string(args, "cmd");
        }
        return (cmd && coding_exec_policy_match_rule(cmd) == AI_EXEC_RULE_FORBID);
    }
    if (strcmp(tool_name, "run_checks") == 0) {
        const csilk_json_t* cmds = csilk_json_get_array(args, "commands");
        if (cmds && csilk_json_is_array(cmds)) {
            size_t n = csilk_json_array_size(cmds);
            for (size_t i = 0; i < n; i++) {
                const csilk_json_t* it = csilk_json_array_get(cmds, i);
                const char*         cs = csilk_json_is_string(it)
                                             ? csilk_json_string_value(it)
                                             : (it ? csilk_json_get_string(it, "command") : NULL);
                if (cs && coding_exec_policy_match_rule(cs) == AI_EXEC_RULE_FORBID) {
                    return true;
                }
            }
        }
        return false;
    }
    if (strcmp(tool_name, "apply_patch") == 0) {
        const char* verify = csilk_json_get_string(args, "verify");
        return (verify && verify[0] && coding_exec_policy_match_rule(verify) == AI_EXEC_RULE_FORBID);
    }
    return false;
}

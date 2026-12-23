#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/coding/coding_sandbox_exec_policy.h"

#include <ctype.h>

static bool

has_unquoted_single_amp(const char* command)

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

    return strpbrk(command, ";|`\n><") != NULL || has_unquoted_single_amp(command) ||

           strstr(command, "&&") != NULL || strstr(command, "||") != NULL ||

           strstr(command, "$(") != NULL;

}

/* ---- forward decls + normalize_leading_binary (shared helpers) ---- */
static const char*
skip_leading_env_assignments(const char* seg);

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
    p = skip_leading_env_assignments(p);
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
        size_t base_len = (size_t)(tok_end - (slash + 1));
        size_t rest_len = strlen(tok_end);
        if (base_len + rest_len + 1 < cap) {
            memcpy(out, slash + 1, base_len);
            memcpy(out + base_len, tok_end, rest_len + 1);
            return;
        }
    }
    snprintf(out, cap, "%s", tmp);
}

/* ---- extract_next_shell_token .. is_safe_readonly_command ---------- */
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

static bool
unwrap_shell_wrapper(const char* seg, char* out, size_t cap, bool* out_was_shell_c)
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
            char opt[256];
            const char* save = p;
            while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "--") == 0) {
                    save = p;
                    break;
                }
                if (strcmp(opt, "-u") == 0 || strcmp(opt, "-C") == 0 || strcmp(opt, "-S") == 0) {
                    char skip_arg[256];
                    (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                    save = p;
                    continue;
                }
                if (opt[0] == '-' || strchr(opt, '=') != NULL) {
                    save = p;
                    continue;
                }
                /* Non-flag, non-assignment token is the command start */
                p = save;
                break;
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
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
            if (strcmp(tok, "stdbuf") == 0 || strcmp(tok, "sudo") == 0) {
                char opt[128];
                const char* save = p;
                while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                    if (strcmp(opt, "--") == 0) {
                        save = p;
                        break;
                    }
                    if ((strcmp(tok, "sudo") == 0 &&
                         (strcmp(opt, "-u") == 0 || strcmp(opt, "-g") == 0 ||
                          strcmp(opt, "-C") == 0 || strcmp(opt, "-h") == 0)) ||
                        (strcmp(tok, "stdbuf") == 0 &&
                         (strcmp(opt, "-i") == 0 || strcmp(opt, "-o") == 0 ||
                          strcmp(opt, "-e") == 0))) {
                        char skip_arg[128];
                        (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                        save = p;
                        continue;
                    }
                    if (opt[0] == '-') {
                        save = p;
                        continue;
                    }
                    p = save;
                    break;
                }
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (strcmp(tok, "eval") == 0 && *p) {
                char inner_eval[2048];
                if (coding_sandbox_exec_extract_next_shell_token(&p, inner_eval, sizeof(inner_eval)) && inner_eval[0]) {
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
            char opt[128];
            const char* save = p;
            while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "-n") == 0 || strcmp(opt, "--adjustment") == 0) {
                    char skip_arg[128];
                    (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                    save = p;
                    continue;
                }
                if (opt[0] == '-') {
                    save = p;
                    continue;
                }
                p = save;
                break;
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (*p) {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            break;
        }
        if (strcmp(tok, "timeout") == 0) {
            char opt[128];
            bool skipped_duration = false;
            const char* save = p;
            while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "--") == 0) {
                    save = p;
                    continue;
                }
                if (strcmp(opt, "-s") == 0 || strcmp(opt, "-k") == 0 ||
                    strcmp(opt, "--signal") == 0 || strcmp(opt, "--kill-after") == 0) {
                    char skip_arg[128];
                    (void)coding_sandbox_exec_extract_next_shell_token(&p, skip_arg, sizeof(skip_arg));
                    save = p;
                    continue;
                }
                if (!skipped_duration && opt[0] == '-') {
                    save = p;
                    continue;
                }
                if (!skipped_duration) {
                    skipped_duration = true;
                    save = p;
                    continue;
                }
                p = save;
                break;
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (skipped_duration && *p) {
                snprintf(cur, sizeof(cur), "%s", p);
                unwrapped_any = true;
                continue;
            }
            break;
        }
        if (strcmp(tok, "sh") == 0 || strcmp(tok, "bash") == 0 || strcmp(tok, "zsh") == 0 ||
            strcmp(tok, "dash") == 0 || strcmp(tok, "ash") == 0) {
            char opt[128];
            bool saw_c = false;
            while (coding_sandbox_exec_extract_next_shell_token(&p, opt, sizeof(opt))) {
                if (strcmp(opt, "--") == 0) {
                    break;
                }
                if (opt[0] != '-') {
                    break;
                }
                if (opt[1] == '-') {
                    if (strcmp(opt, "--login") == 0 || strcmp(opt, "--noprofile") == 0 ||
                        strcmp(opt, "--norc") == 0) {
                        continue;
                    }
                    break;
                }
                if (strchr(opt + 1, 'c') != NULL) {
                    saw_c = true;
                    break;
                }
            }
            if (saw_c) {
                const char* save_c = p;
                char        maybe_dd[16];
                if (coding_sandbox_exec_extract_next_shell_token(&p, maybe_dd, sizeof(maybe_dd)) &&
                    strcmp(maybe_dd, "--") != 0) {
                    p = save_c;
                }
                char inner[2048];
                if (coding_sandbox_exec_extract_next_shell_token(&p, inner, sizeof(inner)) && inner[0]) {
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

static bool
cmd_contains_flag_token(const char* cmd, const char* flag)
{
    if (!cmd || !flag || !flag[0]) {
        return false;
    }
    size_t flen = strlen(flag);
    const char* p = cmd;
    while ((p = strstr(p, flag)) != NULL) {
        bool left_ok = (p == cmd || isspace((unsigned char)p[-1]));
        bool right_ok = (p[flen] == '\0' || isspace((unsigned char)p[flen]) || p[flen] == '=');
        if (left_ok && right_ok) {
            return true;
        }
        p += flen;
    }
    return false;
}

static bool
is_dangerous_command_text(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    static const char* const k_danger[] = {
        "rm -rf",       "rm -fr",      "rm -r ",     "rm --recursive",
        "sudo ",        "su ",         "doas ",      "chmod 777",
        "chmod -R",     "chown ",      "git push",   "git reset --hard",
        "git clean -f", "git clean -d","curl ",      "wget ",
        "nc ",          "ncat ",       "ssh ",       "scp ",
        "rsync ",       "dd ",         "mkfs",       "fdisk",
        "parted",       "kill -9",     "pkill ",     "killall ",
        "npm publish",  "cargo publish","twine upload","eval ",
        ":(){",         "python -c",   "python3 -c", "perl -e",
        "node -e",      "ruby -e",
    };
    for (size_t i = 0; i < sizeof(k_danger) / sizeof(k_danger[0]); i++) {
        if (strcasestr(command, k_danger[i]) != NULL) {
            return true;
        }
    }
    return false;
}

bool
coding_sandbox_exec_is_dangerous_command(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    if (is_dangerous_command_text(command)) {
        return true;
    }
    char norm[2048];
    coding_sandbox_exec_normalize_leading_binary(command, norm, sizeof(norm));
    if (norm[0] && is_dangerous_command_text(norm)) {
        return true;
    }
    char unwrapped[2048];
    if (unwrap_shell_wrapper(command, unwrapped, sizeof(unwrapped), NULL) && unwrapped[0]) {
        if (is_dangerous_command_text(unwrapped)) {
            return true;
        }
        coding_sandbox_exec_normalize_leading_binary(unwrapped, norm, sizeof(norm));
        if (norm[0] && is_dangerous_command_text(norm)) {
            return true;
        }
    }
    return false;
}

bool
coding_sandbox_exec_is_safe_readonly_command(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    /* Reject shell chaining / backgrounding / redirections / grouping / newlines as safe read-only. */
    if (strpbrk(command, ";|><`$\n(){}") != NULL || has_unquoted_single_amp(command) ||
        strstr(command, "&&") != NULL || strstr(command, "||") != NULL) {
        return false;
    }
    char norm[2048];
    coding_sandbox_exec_normalize_leading_binary(command, norm, sizeof(norm));
    const char* cmd = norm[0] ? norm : command;
    while (*cmd && isspace((unsigned char)*cmd)) {
        cmd++;
    }
    if (!cmd[0]) {
        return false;
    }

    if (strncmp(cmd, "find", 4) == 0 && (cmd[4] == '\0' || isspace((unsigned char)cmd[4]))) {
        static const char* const k_find_unsafe[] = {
            "-exec", "-execdir", "-ok", "-okdir", "-delete",
            "-fls", "-fprint", "-fprintf", "-fprint0",
        };
        for (size_t i = 0; i < sizeof(k_find_unsafe) / sizeof(k_find_unsafe[0]); i++) {
            if (cmd_contains_flag_token(cmd, k_find_unsafe[i])) {
                return false;
            }
        }
        return true;
    }

    if ((strncmp(cmd, "rg ", 3) == 0 || strncmp(cmd, "grep ", 5) == 0)) {
        if (cmd_contains_flag_token(cmd, "--pre") || cmd_contains_flag_token(cmd, "--pre-glob")) {
            return false;
        }
        return true;
    }

    if (strncmp(cmd, "git ", 4) == 0) {
        if (cmd_contains_flag_token(cmd, "--output") || cmd_contains_flag_token(cmd, "-c")) {
            return false;
        }
        if (strncmp(cmd, "git branch", 10) == 0 &&
            (cmd[10] == '\0' || isspace((unsigned char)cmd[10]))) {
            static const char* const k_branch_mut[] = {
                "-d", "-D", "-m", "-M", "-c", "-C", "-f",
                "--delete", "--move", "--copy", "--force",
                "--set-upstream-to", "--unset-upstream",
            };
            for (size_t i = 0; i < sizeof(k_branch_mut) / sizeof(k_branch_mut[0]); i++) {
                if (cmd_contains_flag_token(cmd, k_branch_mut[i])) {
                    return false;
                }
            }
            return true;
        }
    }

    static const char* const k_safe_prefixes[] = {
        "ls",         "pwd",       "cat ",      "head ",      "tail ",
        "wc ",        "echo ",     "uname",     "which ",     "git status",
        "git diff",   "git log",   "git show",  "git rev-parse", "tree",
        "stat ",      "file ",
    };
    for (size_t i = 0; i < sizeof(k_safe_prefixes) / sizeof(k_safe_prefixes[0]); i++) {
        size_t len = strlen(k_safe_prefixes[i]);
        if (strncmp(cmd, k_safe_prefixes[i], len) == 0) {
            if (k_safe_prefixes[i][len - 1] == ' ' || cmd[len] == '\0' ||
                isspace((unsigned char)cmd[len])) {
                return true;
            }
        }
    }
    return false;
}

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

static const char*
skip_leading_env_assignments(const char* seg)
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

static ai_exec_rule_action_t
match_raw_segment_locked(const char* seg, char* out_just, size_t just_cap)
{
    char norm[2048];
    coding_sandbox_exec_normalize_leading_binary(seg, norm, sizeof(norm));
    const char* p = norm[0] ? norm : skip_leading_env_assignments(seg);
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

static ai_exec_rule_action_t
match_single_segment_locked(const char* seg, char* out_just, size_t just_cap)
{
    char outer_just[160] = {0};
    ai_exec_rule_action_t act = match_raw_segment_locked(seg, outer_just, sizeof(outer_just));
    char inner[2048];
    bool was_shell_c = false;
    if (unwrap_shell_wrapper(seg, inner, sizeof(inner), &was_shell_c) && inner[0]) {
        /* Scan inner command segments so `bash -c "npm publish"` still hits forbid/prompt */
        char        inner_best_just[160] = {0};
        ai_exec_rule_action_t inner_act = AI_EXEC_RULE_NONE;
        bool        saw = false;
        bool        all_allow = true;
        char        quote = 0;
        const char* q = inner;
        const char* start = inner;
        for (;;) {
            bool   at_end = (*q == '\0');
            bool   is_sep = false;
            size_t sep_len = 0;
            if (!at_end) {
                if (quote) {
                    if (*q == '\\' && quote == '"' && q[1]) {
                        q += 2;
                        continue;
                    }
                    if (*q == quote) {
                        quote = 0;
                    }
                    q++;
                    continue;
                }
                if (*q == '\\' && q[1]) {
                    q += 2;
                    continue;
                }
                if (*q == '\'' || *q == '"') {
                    quote = *q++;
                    continue;
                }
                if (q[0] == '&' && q[1] == '&') {
                    is_sep = true;
                    sep_len = 2;
                } else if (q[0] == '|' && q[1] == '|') {
                    is_sep = true;
                    sep_len = 2;
                } else if (*q == '&' && !(q > inner && (q[-1] == '>' || q[-1] == '<'))) {
                    is_sep = true;
                    sep_len = 1;
                } else if (*q == ';' || *q == '|' || *q == '\n') {
                    is_sep = true;
                    sep_len = 1;
                }
            }
            if (at_end || is_sep) {
                size_t slen = (size_t)(q - start);
                const char* ts = start;
                while (slen > 0 && isspace((unsigned char)*ts)) {
                    ts++;
                    slen--;
                }
                while (slen > 0 && isspace((unsigned char)ts[slen - 1])) {
                    slen--;
                }
                if (slen > 0) {
                    char* sbuf = (char*)malloc(slen + 1);
                    if (sbuf) {
                        memcpy(sbuf, ts, slen);
                        sbuf[slen] = '\0';
                        char sj[160] = {0};
                        ai_exec_rule_action_t sa = match_raw_segment_locked(sbuf, sj, sizeof(sj));
                        free(sbuf);
                        saw = true;
                        if (sa == AI_EXEC_RULE_FORBID) {
                            inner_act = AI_EXEC_RULE_FORBID;
                            snprintf(inner_best_just, sizeof(inner_best_just), "%s", sj);
                            break;
                        }
                        if (sa == AI_EXEC_RULE_PROMPT && inner_act < AI_EXEC_RULE_PROMPT) {
                            inner_act = AI_EXEC_RULE_PROMPT;
                            snprintf(inner_best_just, sizeof(inner_best_just), "%s", sj);
                        }
                        if (sa != AI_EXEC_RULE_ALLOW) {
                            all_allow = false;
                        }
                    }
                }
                if (at_end) {
                    break;
                }
                q += sep_len;
                start = q;
                continue;
            }
            q++;
        }
        if (inner_act == AI_EXEC_RULE_NONE && saw && all_allow && !was_shell_c) {
            inner_act = AI_EXEC_RULE_ALLOW;
        }
        /* Never downgrade FORBID/PROMPT; never auto-allow shell -c from inner alone */
        if (inner_act == AI_EXEC_RULE_FORBID ||
            (inner_act == AI_EXEC_RULE_PROMPT && act < AI_EXEC_RULE_PROMPT) ||
            (inner_act == AI_EXEC_RULE_ALLOW && act == AI_EXEC_RULE_NONE && !was_shell_c)) {
            act = inner_act;
            if (inner_best_just[0]) {
                snprintf(outer_just, sizeof(outer_just), "%s", inner_best_just);
            }
        }
    }
    if (out_just && just_cap > 0) {
        snprintf(out_just, just_cap, "%s", outer_just);
    }
    return act;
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

    size_t      added = 0;
    const char* p = buf;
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
    const char* p = norm[0] ? norm : skip_leading_env_assignments(cmd);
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

/* coding_subagent_routing.c -- subagent task routing, role inference, L1 prompt
   building, and agent-definition file creation, extracted from coding_subagent.c.
   Shared string helpers (coding_sa_trim_inplace, ...) are defined in
   coding_subagent.c and declared in coding_subagent_shared.h.
*/

#include "services/ai/coding/coding_subagent.h"
#include "services/ai/coding/coding_subagent_shared.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} sa_strbuf_t;

static void
sa_sb_append_n(sa_strbuf_t* sb, const char* s, size_t n)
{
    if (!sb || !s || n == 0) {
        return;
    }
    if (sb->len + n + 1 > sb->cap) {
        size_t ncap = sb->cap == 0 ? 1024 : sb->cap * 2;
        while (ncap < sb->len + n + 1) {
            ncap *= 2;
        }
        char* nb = (char*)realloc(sb->data, ncap);
        if (!nb) {
            return;
        }
        sb->data = nb;
        sb->cap = ncap;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void
sa_sb_append(sa_strbuf_t* sb, const char* s)
{
    if (s) {
        sa_sb_append_n(sb, s, strlen(s));
    }
}

static void
sa_append_signal(char* dst, size_t cap, const char* tok)
{
    if (!dst || cap == 0 || !tok || !tok[0]) {
        return;
    }
    if (strstr(dst, tok) != NULL) {
        return;
    }
    size_t cur = strlen(dst);
    if (cur > 0 && cur + 2 < cap) {
        dst[cur++] = ',';
        dst[cur++] = ' ';
        dst[cur] = '\0';
    }
    if (cur < cap - 1) {
        snprintf(dst + cur, cap - cur, "%s", tok);
    }
}

static bool
contains_any_ci(const char* haystack, const char* const* needles, size_t count, const char** out_hit)
{
    if (!haystack || !haystack[0]) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (needles[i] && needles[i][0] && strcasestr(haystack, needles[i]) != NULL) {
            if (out_hit) {
                *out_hit = needles[i];
            }
            return true;
        }
    }
    return false;
}

static size_t
match_csv_triggers(const char* prompt,
                   const char* csv,
                   char*       first_match,
                   size_t      first_cap)
{
    if (first_match && first_cap > 0) {
        first_match[0] = '\0';
    }
    if (!prompt || !prompt[0] || !csv || !csv[0]) {
        return 0;
    }
    char* copy = strdup(csv);
    if (!copy) {
        return 0;
    }
    size_t hits = 0;
    char*  sp = NULL;
    for (char* tok = strtok_r(copy, ",", &sp); tok; tok = strtok_r(NULL, ",", &sp)) {
        char* t = coding_sa_trim_inplace(tok);
        if (strlen(t) < 2) {
            continue;
        }
        if (strcasestr(prompt, t) != NULL) {
            if (hits == 0 && first_match && first_cap > 0) {
                snprintf(first_match, first_cap, "%s", t);
            }
            hits++;
        }
    }
    free(copy);
    return hits;
}

static bool
prompt_has_opt_out(const char* prompt)
{
    static const char* const k_optout[] = {
        "don't use subagent",
        "do not use subagent",
        "no subagent",
        "without subagent",
        "do not delegate",
        "don't delegate",
        "no delegation",
        "不要用 subagent",
        "不用 subagent",
        "不要使用 subagent",
        "不要用子代理",
        "不用子代理",
        "不要使用子代理",
        "不要委派",
        "别用子代理",
    };
    return contains_any_ci(prompt, k_optout, sizeof(k_optout) / sizeof(k_optout[0]), NULL);
}

static bool
prompt_has_parallel_structure(const char* prompt)
{
    static const char* const k_par[] = {
        "in parallel",
        "simultaneously",
        "at the same time",
        "compare ",
        "both ",
        "multiple modules",
        "frontend and backend",
        "并行",
        "同时",
        "分别",
        "前后端",
        "对比",
        "多角度",
        "一方面",
        "另一方面",
        "逐个",
    };
    if (contains_any_ci(prompt, k_par, sizeof(k_par) / sizeof(k_par[0]), NULL)) {
        return true;
    }
    if (strstr(prompt, "1.") != NULL && strstr(prompt, "2.") != NULL) {
        return true;
    }
    if (strstr(prompt, "1、") != NULL && strstr(prompt, "2、") != NULL) {
        return true;
    }
    if (strstr(prompt, "①") != NULL && strstr(prompt, "②") != NULL) {
        return true;
    }
    int bullets = 0;
    const char* p = prompt;
    while (*p) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if ((*p == '-' || *p == '*') && p[1] == ' ') {
            bullets++;
            if (bullets >= 3) {
                return true;
            }
        }
        const char* nl = strchr(p, '\n');
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    return false;
}

static bool
prompt_has_broad_scope(const char* prompt)
{
    static const char* const k_broad[] = {
        "entire",
        "whole repo",
        "all files",
        "all modules",
        "across ",
        "multiple files",
        "codebase",
        "全仓库",
        "整个项目",
        "所有文件",
        "多个模块",
        "多个文件",
        "全链路",
        "跨模块",
    };
    return contains_any_ci(prompt, k_broad, sizeof(k_broad) / sizeof(k_broad[0]), NULL);
}

static bool
prompt_refs_prior_context(const char* prompt)
{
    static const char* const k_ref[] = {
        "above",
        "earlier",
        "previous",
        "based on that",
        "continue",
        "刚才",
        "上面",
        "前面",
        "基于上面",
        "继续",
    };
    return contains_any_ci(prompt, k_ref, sizeof(k_ref) / sizeof(k_ref[0]), NULL);
}

void
coding_subagent_route_task(const coding_subagent_route_input_t* in,
                           coding_subagent_route_t*             out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->strategy = CODING_SUBAGENT_STRATEGY_DIRECT;
    out->recommended_mode = AI_SANDBOX_READ_ONLY;
    snprintf(out->recommended_role, sizeof(out->recommended_role), "default");

    if (!in || !in->user_prompt || !in->user_prompt[0]) {
        snprintf(out->reason, sizeof(out->reason), "empty prompt");
        return;
    }
    bool write_capable = (in->parent_sandbox != AI_SANDBOX_READ_ONLY &&
                          in->parent_approval == AI_APPROVAL_NEVER);
    out->write_capable = write_capable;

    if (in->auto_mode == CODING_SUBAGENT_AUTO_OFF) {
        snprintf(out->reason, sizeof(out->reason), "auto_mode is off");
        return;
    }
    if (in->subagent_depth > 0) {
        snprintf(out->reason, sizeof(out->reason), "nested subagent depth > 0");
        return;
    }
    if (prompt_has_opt_out(in->user_prompt)) {
        snprintf(out->reason, sizeof(out->reason), "explicit opt-out in prompt");
        return;
    }

    const char* p = in->user_prompt;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    size_t trimmed_len = strlen(p);
    while (trimmed_len > 0 && isspace((unsigned char)p[trimmed_len - 1])) {
        trimmed_len--;
    }

    bool parallel_struct = prompt_has_parallel_structure(in->user_prompt);
    bool broad_scope = prompt_has_broad_scope(in->user_prompt);
    bool ctx_pressure =
        (in->context_window > 0 &&
         (in->estimated_context_tokens * 100) / (size_t)in->context_window >= 55) ||
        in->history_msg_count >= 14;

    coding_subagent_def_t defs[32];
    size_t                dn = coding_subagent_discover_defs(in->workspace_root, defs, 32);

    int  best_idx = -1;
    int  best_score = 0;
    bool best_custom_match = false;
    char best_sig[256] = {0};

    int second_idx = -1;
    int second_score = 0;

    int scores[32];
    memset(scores, 0, sizeof(scores));

    for (size_t i = 0; i < dn; i++) {
        const coding_subagent_def_t* d = &defs[i];
        if (!d->auto_invoke) {
            continue;
        }
        bool is_builtin = (strcmp(d->source, "builtin") == 0);
        int  sc = 0;
        bool custom_hit = false;
        char sig[256] = {0};
        char first_tok[96] = {0};

        if (!is_builtin) {
            size_t hits = match_csv_triggers(in->user_prompt, d->triggers, first_tok, sizeof(first_tok));
            if (hits > 0) {
                sc = 50 + (int)((hits - 1) * 15);
                if (sc > 95) {
                    sc = 95;
                }
                custom_hit = true;
                sa_append_signal(sig, sizeof(sig), first_tok);
            }
            char at_name[72];
            snprintf(at_name, sizeof(at_name), "@%s", d->name);
            if (strcasestr(in->user_prompt, at_name) != NULL ||
                (strlen(d->name) >= 4 && strcasestr(in->user_prompt, d->name) != NULL)) {
                sc += 45;
                if (sc > 98) {
                    sc = 98;
                }
                custom_hit = true;
                sa_append_signal(sig, sizeof(sig), d->name);
            }
            if (d->mode == AI_SANDBOX_WORKSPACE_WRITE && !write_capable && sc > 0) {
                sc -= 5;
                sa_append_signal(sig, sizeof(sig), "read_only_clamped");
            }
        } else if (strcmp(d->name, "explorer") == 0) {
            size_t hits = match_csv_triggers(in->user_prompt, d->triggers, first_tok, sizeof(first_tok));
            if (hits > 0) {
                sc = 35 + (int)((hits - 1) * 15);
                if (sc > 75) {
                    sc = 75;
                }
                sa_append_signal(sig, sizeof(sig), first_tok);
            }
            if (broad_scope) {
                sc += 20;
                sa_append_signal(sig, sizeof(sig), "broad_scope");
            }
            if (hits > 0 && trimmed_len >= 160) {
                sc += 10;
                sa_append_signal(sig, sizeof(sig), "complex_prompt");
            }
        } else if (strcmp(d->name, "reviewer") == 0) {
            size_t hits = match_csv_triggers(in->user_prompt, d->triggers, first_tok, sizeof(first_tok));
            if (hits > 0) {
                sc = 40 + (int)((hits - 1) * 15);
                if (sc > 80) {
                    sc = 80;
                }
                sa_append_signal(sig, sizeof(sig), first_tok);
                static const char* const k_rev_ctx[] = {
                    "diff", "commit", "pull request", "改动", "提交", "代码",
                };
                if (contains_any_ci(
                        in->user_prompt, k_rev_ctx, sizeof(k_rev_ctx) / sizeof(k_rev_ctx[0]), NULL)) {
                    sc += 15;
                    sa_append_signal(sig, sizeof(sig), "review_target");
                }
            }
        } else if (strcmp(d->name, "worker") == 0) {
            if (write_capable) {
                size_t hits =
                    match_csv_triggers(in->user_prompt, d->triggers, first_tok, sizeof(first_tok));
                if (hits > 0) {
                    sc = 30 + (int)((hits - 1) * 15);
                    if (sc > 70) {
                        sc = 70;
                    }
                    sa_append_signal(sig, sizeof(sig), first_tok);
                    if (broad_scope) {
                        sc += 20;
                        sa_append_signal(sig, sizeof(sig), "broad_scope");
                    }
                    if (parallel_struct) {
                        sc += 15;
                        sa_append_signal(sig, sizeof(sig), "parallel");
                    }
                }
            }
        }

        scores[i] = sc;
        if (sc > best_score) {
            second_idx = best_idx;
            second_score = best_score;
            best_idx = (int)i;
            best_score = sc;
            best_custom_match = custom_hit;
            snprintf(best_sig, sizeof(best_sig), "%s", sig);
        } else if (sc > second_score) {
            second_idx = (int)i;
            second_score = sc;
        }
    }

    if (best_idx >= 0 && best_score > 0 && ctx_pressure &&
        defs[best_idx].mode == AI_SANDBOX_READ_ONLY) {
        best_score += 15;
        sa_append_signal(best_sig, sizeof(best_sig), "context_pressure");
    }

    if (parallel_struct && best_score > 0) {
        sa_append_signal(best_sig, sizeof(best_sig), "parallel");
    }

    if (trimmed_len < 12 && !best_custom_match && best_score < 50) {
        snprintf(out->reason, sizeof(out->reason), "short prompt kept direct");
        return;
    }

    int threshold = (in->auto_mode == CODING_SUBAGENT_AUTO_AGGRESSIVE) ? 25 : 45;
    if (best_idx >= 0 && (best_score >= threshold || (parallel_struct && best_score >= 30))) {
        const coding_subagent_def_t* b = &defs[best_idx];
        out->should_delegate = true;
        out->confidence = best_score > 98 ? 98 : best_score;
        snprintf(out->recommended_role, sizeof(out->recommended_role), "%s", b->name);
        out->recommended_mode =
            (b->mode == AI_SANDBOX_WORKSPACE_WRITE && write_capable)
                ? AI_SANDBOX_WORKSPACE_WRITE
                : AI_SANDBOX_READ_ONLY;
        if (second_idx >= 0 && second_idx != best_idx && second_score >= 35 &&
            strcmp(defs[second_idx].name, "default") != 0 &&
            (strcmp(defs[second_idx].name, "worker") != 0 || write_capable)) {
            snprintf(out->secondary_role, sizeof(out->secondary_role), "%s", defs[second_idx].name);
        }
        out->strategy = (parallel_struct || out->secondary_role[0] != '\0')
                            ? CODING_SUBAGENT_STRATEGY_SPAWN_PARALLEL
                            : CODING_SUBAGENT_STRATEGY_DELEGATE_SYNC;
        out->fork_context =
            (in->history_msg_count >= 4 && prompt_refs_prior_context(in->user_prompt));
        snprintf(out->matched_signals, sizeof(out->matched_signals), "%s", best_sig);
        snprintf(out->reason,
                 sizeof(out->reason),
                 "matched role '%.48s'%s%.48s via [%.128s] (mode=%s, confidence=%d%%)",
                 out->recommended_role,
                 out->secondary_role[0] ? " + " : "",
                 out->secondary_role[0] ? out->secondary_role : "",
                 out->matched_signals[0] ? out->matched_signals : "heuristic",
                 ai_sandbox_mode_to_string(out->recommended_mode),
                 out->confidence);
    } else {
        snprintf(out->reason,
                 sizeof(out->reason),
                 "score %d below threshold %d; handle directly",
                 best_score,
                 threshold);
    }
}

bool
coding_subagent_infer_role(const char*          workspace_root,
                           const char*          task_text,
                           ai_sandbox_mode_t    parent_sandbox,
                           ai_approval_policy_t parent_approval,
                           char*                out_role,
                           size_t               role_cap)
{
    if (!out_role || role_cap == 0) {
        return false;
    }
    snprintf(out_role, role_cap, "default");
    if (!task_text || !task_text[0]) {
        return false;
    }
    coding_subagent_route_input_t rin = {
        .workspace_root = workspace_root,
        .user_prompt = task_text,
        .parent_sandbox = parent_sandbox,
        .parent_approval = parent_approval,
        .auto_mode = CODING_SUBAGENT_AUTO_AGGRESSIVE,
        .subagent_depth = 0,
    };
    coding_subagent_route_t route;
    coding_subagent_route_task(&rin, &route);
    if (route.should_delegate && route.confidence >= 30 && route.recommended_role[0] &&
        strcmp(route.recommended_role, "default") != 0) {
        snprintf(out_role, role_cap, "%s", route.recommended_role);
        return true;
    }
    return false;
}

char*
coding_subagent_build_l1_prompt_ex(const char*                 workspace_root,
                                   coding_subagent_auto_mode_t auto_mode,
                                   ai_sandbox_mode_t           parent_sandbox,
                                   ai_approval_policy_t        parent_approval)
{
    coding_subagent_def_t defs[32];
    size_t                n = coding_subagent_discover_defs(workspace_root, defs, 32);
    if (n == 0) {
        return NULL;
    }
    bool write_capable = (parent_sandbox != AI_SANDBOX_READ_ONLY &&
                          parent_approval == AI_APPROVAL_NEVER);

    sa_strbuf_t sb = {0};
    sa_sb_append(&sb,
                 "\n\n[AVAILABLE SUBAGENT ROLES]\n"
                 "Use `delegate_task` for bounded synchronous delegation, or `spawn_agent` / "
                 "`wait_agent` / `send_to_agent` / `list_agents` / `close_agent` for parallel "
                 "async multi-turn subagents:\n");

    char line[1024];
    for (size_t i = 0; i < n; i++) {
        snprintf(line,
                 sizeof(line),
                 "- `%.63s` (%.31s, %s%s): %.511s\n",
                 defs[i].name,
                 defs[i].source,
                 ai_sandbox_mode_to_string(defs[i].mode),
                 defs[i].auto_invoke ? "" : ", auto_invoke=false",
                 defs[i].description);
        sa_sb_append(&sb, line);
        if (defs[i].when_to_use[0]) {
            snprintf(line, sizeof(line), "  when_to_use: %s\n", defs[i].when_to_use);
            sa_sb_append(&sb, line);
        }
        if (strcmp(defs[i].source, "builtin") != 0 && defs[i].triggers[0]) {
            snprintf(line, sizeof(line), "  triggers: %s\n", defs[i].triggers);
            sa_sb_append(&sb, line);
        }
    }

    if (auto_mode == CODING_SUBAGENT_AUTO_OFF) {
        sa_sb_append(
            &sb,
            "\nAutomatic delegation is disabled (`subagents.auto_mode=off`). "
            "Only invoke subagents when explicitly requested by the user.\n");
        return sb.data;
    }

    sa_sb_append(&sb, "\n[AUTONOMOUS DELEGATION POLICY]\n");
    if (auto_mode == CODING_SUBAGENT_AUTO_AGGRESSIVE) {
        sa_sb_append(
            &sb,
            "- Aggressive mode is active: strongly prefer delegating non-trivial exploration, "
            "review, verification, or separable sub-tasks to specialist subagents right away "
            "to keep the main context focused.\n");
    }
    sa_sb_append(
        &sb,
        "- Proactively delegate without waiting for the user to ask when the task involves:\n"
        "  1. Broad codebase exploration, architecture mapping, or tracing call chains -> `explorer`.\n"
        "  2. Code/diff review, security/bug audit, or independent post-edit verification -> `reviewer`.\n"
        "  3. A task matching a custom role's `when_to_use` / `triggers`.\n"
        "  4. Two or more independent subtasks -> launch in parallel with `spawn_agent(..., background=true)` then collect via `wait_agent(wait_all=true)`.\n");
    if (write_capable) {
        sa_sb_append(
            &sb,
            "- Write subagents are ENABLED (`worker` with `workspace-write`) for bounded multi-file edits or parallel test writing.\n");
    } else {
        sa_sb_append(
            &sb,
            "- Write subagents are currently CLAMPED to `read-only` (requires workspace-write + approval never). Delegate research/review to subagents and apply edits directly in the main agent.\n");
    }
    sa_sb_append(
        &sb,
        "- Do NOT delegate trivial questions, greetings, or quick single-file reads/edits.\n"
        "- Omit `role` or pass `role=\"auto\"` to auto-infer the best specialist role from the task.\n"
        "- Close finished async subagents with `close_agent`, and synthesize concrete `file:line` findings.\n");
    return sb.data;
}

char*
coding_subagent_build_l1_prompt(const char* workspace_root)
{
    return coding_subagent_build_l1_prompt_ex(workspace_root,
                                              coding_subagent_get_auto_mode(),
                                              AI_SANDBOX_WORKSPACE_WRITE,
                                              AI_APPROVAL_ON_REQUEST);
}

char*
coding_subagent_build_routing_hint(const coding_subagent_route_input_t* in,
                                   const coding_subagent_route_t*       route)
{
    (void)in;
    if (!route || !route->should_delegate) {
        return NULL;
    }
    sa_strbuf_t sb = {0};
    char        line[512];
    sa_sb_append(&sb, "\n\n[SUBAGENT AUTO-ROUTING HINT]\n");
    if (route->secondary_role[0]) {
        snprintf(line,
                 sizeof(line),
                 "- recommended_strategy: %s\n"
                 "- recommended_role: %s (secondary: %s)\n"
                 "- recommended_sandbox: %s\n"
                 "- write_subagents: %s\n"
                 "- confidence: %d%%\n",
                 coding_subagent_strategy_to_string(route->strategy),
                 route->recommended_role,
                 route->secondary_role,
                 ai_sandbox_mode_to_string(route->recommended_mode),
                 route->write_capable ? "enabled" : "read-only clamped",
                 route->confidence);
    } else {
        snprintf(line,
                 sizeof(line),
                 "- recommended_strategy: %s\n"
                 "- recommended_role: %s\n"
                 "- recommended_sandbox: %s\n"
                 "- write_subagents: %s\n"
                 "- confidence: %d%%\n",
                 coding_subagent_strategy_to_string(route->strategy),
                 route->recommended_role,
                 ai_sandbox_mode_to_string(route->recommended_mode),
                 route->write_capable ? "enabled" : "read-only clamped",
                 route->confidence);
    }
    sa_sb_append(&sb, line);
    if (route->fork_context) {
        sa_sb_append(&sb, "- fork_context: true (recent parent conversation seems relevant)\n");
    }
    if (route->matched_signals[0]) {
        snprintf(line, sizeof(line), "- matched_signals: %s\n", route->matched_signals);
        sa_sb_append(&sb, line);
    }
    if (route->strategy == CODING_SUBAGENT_STRATEGY_SPAWN_PARALLEL) {
        sa_sb_append(
            &sb,
            "- action: Consider launching independent sub-tasks concurrently with `spawn_agent(..., background=true)`, collecting results via `wait_agent(wait_all=true)`, and closing them with `close_agent`. You retain final judgment if the task turns out trivial.\n");
    } else {
        snprintf(line,
                 sizeof(line),
                 "- action: Consider delegating via `delegate_task(role=\"%s\", mode=\"%s\", ...)` to keep main context clean. You retain final judgment if a quick direct lookup suffices.\n",
                 route->recommended_role,
                 ai_sandbox_mode_to_string(route->recommended_mode));
        sa_sb_append(&sb, line);
    }
    return sb.data;
}

int
coding_subagent_create_def_file_ex(const char*       workspace_root,
                                   bool              workspace_scope,
                                   const char*       name,
                                   const char*       description,
                                   const char*       when_to_use,
                                   const char*       triggers,
                                   ai_sandbox_mode_t mode,
                                   char*             out_path,
                                   size_t            path_cap,
                                   char*             err_buf,
                                   size_t            err_cap)
{
    if (!coding_sa_is_valid_agent_name(name)) {
        coding_sa_set_err(err_buf, err_cap, "invalid agent name (use alphanumeric, '-', '_')");
        return -1;
    }
    char dir[PATH_MAX];
    if (workspace_scope) {
        if (!workspace_root || !workspace_root[0]) {
            coding_sa_set_err(err_buf, err_cap, "workspace_root is required for --workspace");
            return -1;
        }
        if (snprintf(dir, sizeof(dir), "%s/.pico-agent/agents", workspace_root) >=
            (int)sizeof(dir)) {
            coding_sa_set_err(err_buf, err_cap, "path too long");
            return -1;
        }
    } else {
        char pico_home[PATH_MAX];
        if (!coding_sa_get_pico_home_sa(pico_home, sizeof(pico_home))) {
            coding_sa_set_err(err_buf, err_cap, "cannot resolve PICO_AGENT_HOME / HOME");
            return -1;
        }
        if (snprintf(dir, sizeof(dir), "%s/agents", pico_home) >= (int)sizeof(dir)) {
            coding_sa_set_err(err_buf, err_cap, "path too long");
            return -1;
        }
    }
    if (coding_sa_mkdir_p_local(dir) != 0) {
        coding_sa_set_err(err_buf, err_cap, "failed to create agents directory");
        return -1;
    }
    char fp[PATH_MAX];
    if (snprintf(fp, sizeof(fp), "%s/%s.md", dir, name) >= (int)sizeof(fp)) {
        coding_sa_set_err(err_buf, err_cap, "path too long");
        return -1;
    }
    if (access(fp, F_OK) == 0) {
        coding_sa_set_err(err_buf, err_cap, "agent definition file already exists");
        return -1;
    }
    FILE* f = fopen(fp, "wb");
    if (!f) {
        coding_sa_set_err(err_buf, err_cap, strerror(errno));
        return -1;
    }
    const char* desc = (description && description[0])
                           ? description
                           : "Custom bounded coding subagent";
    fprintf(f,
            "---\n"
            "name: %s\n"
            "description: %s\n"
            "mode: %s\n"
            "max_turns: 10\n"
            "auto_invoke: true\n",
            name,
            desc,
            ai_sandbox_mode_to_string(mode));
    if (when_to_use && when_to_use[0]) {
        fprintf(f, "when_to_use: %s\n", when_to_use);
    } else {
        fprintf(f, "# when_to_use: Describe when the main agent should automatically invoke this role\n");
    }
    if (triggers && triggers[0]) {
        fprintf(f, "triggers: %s\n", triggers);
    } else {
        fprintf(f, "# triggers: keyword1,keyword2\n");
    }
    fprintf(f,
            "tools: read_file,list_dir,find_files,search_files\n"
            "---\n\n"
            "Focus strictly on the delegated task and return a concise, factual report with file:line references.\n");
    fclose(f);
    if (out_path && path_cap > 0) {
        snprintf(out_path, path_cap, "%s", fp);
    }
    return 0;
}

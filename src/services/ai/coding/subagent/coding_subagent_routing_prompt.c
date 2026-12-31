/* coding_subagent_routing_prompt.c -- L1 prompt building, routing hint
   formatting, and agent-definition file creation, extracted from
   coding_subagent_routing.c.
*/

#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/subagent/coding_subagent_shared.h"
#include "common/utf8.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
                 "Sync: `delegate_task`. Parallel async: `spawn_agent` / `wait_agent` / `send_to_agent` / `close_agent`.\n");

    char line[1024];
    for (size_t i = 0; i < n; i++) {
        int name_len = (int)pico_utf8_prefix_len(defs[i].name, 63);
        int src_len = (int)pico_utf8_prefix_len(defs[i].source, 31);
        int desc_len = (int)pico_utf8_prefix_len(defs[i].description, 200);
        int when_len = (int)pico_utf8_prefix_len(defs[i].when_to_use, 200);
        if (defs[i].when_to_use[0]) {
            snprintf(line,
                     sizeof(line),
                     "- `%.*s` (%.*s, %s%s): %.*s — use for: %.*s\n",
                     name_len,
                     defs[i].name,
                     src_len,
                     defs[i].source,
                     ai_sandbox_mode_to_string(defs[i].mode),
                     defs[i].auto_invoke ? "" : ", auto_invoke=false",
                     desc_len,
                     defs[i].description,
                     when_len,
                     defs[i].when_to_use);
        } else {
            snprintf(line,
                     sizeof(line),
                     "- `%.*s` (%.*s, %s%s): %.*s\n",
                     name_len,
                     defs[i].name,
                     src_len,
                     defs[i].source,
                     ai_sandbox_mode_to_string(defs[i].mode),
                     defs[i].auto_invoke ? "" : ", auto_invoke=false",
                     desc_len,
                     defs[i].description);
        }
        sa_sb_append(&sb, line);
        if (strcmp(defs[i].source, "builtin") != 0 && defs[i].triggers[0]) {
            int trig_len = (int)pico_utf8_prefix_len(defs[i].triggers, sizeof(line) - 32);
            snprintf(line, sizeof(line), "  triggers: %.*s\n", trig_len, defs[i].triggers);
            sa_sb_append(&sb, line);
        }
    }

    if (auto_mode == CODING_SUBAGENT_AUTO_OFF) {
        sa_sb_append(
            &sb,
            "Automatic delegation is disabled (`subagents.auto_mode=off`); invoke only when requested.\n");
        return sb.data;
    }

    sa_sb_append(&sb, "\n[AUTONOMOUS DELEGATION POLICY]\n");
    if (auto_mode == CODING_SUBAGENT_AUTO_AGGRESSIVE) {
        sa_sb_append(&sb, "- Aggressive mode: delegate non-trivial exploration/review/sub-tasks immediately.\n");
    }
    sa_sb_append(
        &sb,
        "- Delegate proactively: broad exploration -> `explorer`; diff/security/bug review -> `reviewer`; custom role matches; 2+ independent tasks -> parallel `spawn_agent(background=true)` + `wait_agent(wait_all=true)` + `close_agent`.\n");
    if (write_capable) {
        sa_sb_append(&sb, "- Write subagents ENABLED (`worker`, `workspace-write`).\n");
    } else {
        sa_sb_append(&sb, "- Write subagents CLAMPED to `read-only` (needs workspace-write + approval never); apply edits in main agent.\n");
    }
    sa_sb_append(
        &sb,
        "- Skip delegation for trivial Q&A or single-file lookups/edits. Omit `role` or pass `role=\"auto\"` to auto-infer.\n");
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
                 "strategy=%s role=%s (secondary=%s) mode=%s write=%s confidence=%d%%\n",
                 coding_subagent_strategy_to_string(route->strategy),
                 route->recommended_role,
                 route->secondary_role,
                 ai_sandbox_mode_to_string(route->recommended_mode),
                 route->write_capable ? "enabled" : "ro-clamped",
                 route->confidence);
    } else {
        snprintf(line,
                 sizeof(line),
                 "strategy=%s role=%s mode=%s write=%s confidence=%d%%\n",
                 coding_subagent_strategy_to_string(route->strategy),
                 route->recommended_role,
                 ai_sandbox_mode_to_string(route->recommended_mode),
                 route->write_capable ? "enabled" : "ro-clamped",
                 route->confidence);
    }
    sa_sb_append(&sb, line);
    if (route->fork_context) {
        sa_sb_append(&sb, "fork_context=true\n");
    }
    if (route->matched_signals[0]) {
        snprintf(line, sizeof(line), "signals=%s\n", route->matched_signals);
        sa_sb_append(&sb, line);
    }
    if (route->strategy == CODING_SUBAGENT_STRATEGY_SPAWN_PARALLEL) {
        sa_sb_append(
            &sb,
            "action: spawn parallel `spawn_agent(background=true)`, collect via `wait_agent(wait_all=true)`, then `close_agent` (skip if trivial).\n");
    } else {
        snprintf(line,
                 sizeof(line),
                 "action: consider `delegate_task(role=\"%s\", mode=\"%s\", ...)` (skip if trivial).\n",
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

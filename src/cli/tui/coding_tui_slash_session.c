#include "cli/tui/coding_tui_slash_priv.h"
#include "cli/config/coding_config.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool
parse_sandbox_strict(const char* s, ai_sandbox_mode_t* out)
{
    if (!s || !out) {
        return false;
    }
    if (strcmp(s, "read-only") == 0) {
        *out = AI_SANDBOX_READ_ONLY;
        return true;
    }
    if (strcmp(s, "workspace-write") == 0) {
        *out = AI_SANDBOX_WORKSPACE_WRITE;
        return true;
    }
    if (strcmp(s, "danger-full-access") == 0) {
        *out = AI_SANDBOX_DANGER_FULL_ACCESS;
        return true;
    }
    return false;
}

static bool
parse_approval_strict(const char* s, ai_approval_policy_t* out)
{
    if (!s || !out) {
        return false;
    }
    if (strcmp(s, "untrusted") == 0) {
        *out = AI_APPROVAL_UNTRUSTED;
        return true;
    }
    if (strcmp(s, "on-request") == 0) {
        *out = AI_APPROVAL_ON_REQUEST;
        return true;
    }
    if (strcmp(s, "on-failure") == 0) {
        *out = AI_APPROVAL_ON_FAILURE;
        return true;
    }
    if (strcmp(s, "never") == 0) {
        *out = AI_APPROVAL_NEVER;
        return true;
    }
    return false;
}

bool
coding_tui_slash_priv_handle_mode(tui_app_t* app, const char* line)
{
    if (strcmp(line, "/mode") == 0) {
        pthread_mutex_lock(&app->state_lock);
        char msg[160];
        snprintf(msg,
                 sizeof(msg),
                 "Current mode: sandbox=%s approval=%s (Shift+Tab cycles plan/edit/auto)",
                 ai_sandbox_mode_to_string(app->sandbox),
                 ai_approval_policy_to_string(app->approval));
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return true;
    }
    if (strncmp(line, "/mode ", 6) != 0) {
        return false;
    }
    const char*          m = line + 6;
    ai_sandbox_mode_t    want_sb = AI_SANDBOX_WORKSPACE_WRITE;
    ai_approval_policy_t want_ap = AI_APPROVAL_ON_REQUEST;
    bool                 want_plan = false;
    const char*          label = NULL;
    if (strcmp(m, "plan") == 0) {
        want_sb = AI_SANDBOX_READ_ONLY;
        want_ap = AI_APPROVAL_ON_REQUEST;
        want_plan = true;
        label = "Mode set to PLAN (read-only + on-request)";
    } else if (strcmp(m, "edit") == 0) {
        want_sb = AI_SANDBOX_WORKSPACE_WRITE;
        want_ap = AI_APPROVAL_ON_REQUEST;
        want_plan = false;
        label = "Mode set to EDIT (workspace-write + on-request)";
    } else if (strcmp(m, "auto") == 0 || strcmp(m, "yolo") == 0) {
        want_sb = AI_SANDBOX_WORKSPACE_WRITE;
        want_ap = AI_APPROVAL_NEVER;
        want_plan = false;
        label = "Mode set to AUTO (workspace-write + never)";
    }
    if (!label) {
        tui_add_error_msg(app, "Unknown mode (expected: plan | edit | auto)");
        return true;
    }
    pico_config_requirements_t* reqs =
        (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
    if (reqs && pico_coding_requirements_load(reqs, false, NULL, 0) == 0 && reqs->loaded) {
        if (!pico_coding_requirements_allows_sandbox(reqs, want_sb) ||
            !pico_coding_requirements_allows_approval(reqs, want_ap)) {
            char msg[256];
            snprintf(msg,
                     sizeof(msg),
                     "Mode '%s' is disallowed by requirements (%.160s)",
                     m,
                     reqs->source_path);
            free(reqs);
            tui_add_error_msg(app, msg);
            return true;
        }
    }
    free(reqs);
    pthread_mutex_lock(&app->state_lock);
    app->sandbox = want_sb;
    app->approval = want_ap;
    app->plan_mode = want_plan;
    tui_add_entry_locked(app, ENTRY_SYSTEM, "", label);
    app->scroll_offset = 0;
    pthread_mutex_unlock(&app->state_lock);
    return true;
}

bool
coding_tui_slash_priv_handle_clear(tui_app_t* app, const char* line)
{
    if (strcmp(line, "/clear") != 0 && strcmp(line, "/new") != 0) {
        return false;
    }
    if (tui_is_running(app)) {
        tui_add_system_msg(app, "Cannot /clear while a task is running. Press Ctrl+C first.");
        return true;
    }
    pthread_mutex_lock(&app->state_lock);
    for (size_t i = 0; i < app->entry_count; i++) {
        sb_free(&app->entries[i].text);
        sb_free(&app->entries[i].output);
    }
    app->entry_count = 0;
    app->scroll_offset = 0;
    app->has_active_asst = false;
    app->has_active_think = false;
    app->active_plan_summary[0] = '\0';
    app->turn_plan_active = false;
    app->has_running_subagents = false;
    app->turn_ignored_sa_count = 0;
    csilk_json_free(app->history);
    app->history = csilk_json_array();
    ai_approval_session_cache_clear(&app->approval_cache);
    pico_undo_stack_clear(&app->undo_stack);
    coding_subagent_close("all", NULL, 0);
    pico_cli_session_generate_id(app->session_id, sizeof(app->session_id));
    app->session_prompt_tokens = 0;
    app->last_prompt_tokens = 0;
    app->session_cached_tokens = 0;
    app->last_cached_tokens = 0;
    app->session_reasoning_tokens = 0;
    app->compact_count = 0;
    app->active_plan_json[0] = '\0';
    app->session_completion_tokens = 0;
    app->session_total_tokens = 0;
    app->session_tool_calls = 0;
    app->session_cost = 0.0;
    app->turn_count = 0;
    app->last_turn_failed = false;
    sb_clear(&app->last_failed_prompt);
    sb_clear(&app->last_failed_display_prompt);
    app->last_failed_image_count = 0;
    tui_clear_pasted_chunks(app);
    char msg[160];
    snprintf(msg, sizeof(msg), "Conversation and session approvals cleared. New session: %s", app->session_id);
    tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
    pthread_mutex_unlock(&app->state_lock);
    return true;
}

bool
coding_tui_slash_priv_handle_cwd(tui_app_t* app, const char* line)
{
    if (strcmp(line, "/cwd") == 0) {
        char msg[PATH_MAX + 32];
        pthread_mutex_lock(&app->state_lock);
        snprintf(msg, sizeof(msg), "Workspace: %s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return true;
    }
    if (strncmp(line, "/cwd ", 5) != 0) {
        return false;
    }
    if (tui_is_running(app)) {
        tui_add_system_msg(app, "Cannot switch workspace while a task is running.");
        return true;
    }
    char next_real[PATH_MAX];
    if (realpath(line + 5, next_real)) {
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->workspace_root, sizeof(app->workspace_root), "%s", next_real);
        tui_clear_at_cache(app);
        pthread_mutex_unlock(&app->state_lock);
        tui_refresh_git_summary(app);
        char msg[PATH_MAX + 32];
        snprintf(msg, sizeof(msg), "Workspace switched to: %s", next_real);
        tui_add_system_msg(app, msg);
    } else {
        char msg[512];
        snprintf(msg, sizeof(msg), "Invalid directory: %s", line + 5);
        tui_add_error_msg(app, msg);
    }
    return true;
}

bool
coding_tui_slash_priv_handle_sandbox(tui_app_t* app, const char* line)
{
    if (strcmp(line, "/sandbox") == 0) {
        char msg[192];
        pthread_mutex_lock(&app->state_lock);
        snprintf(msg,
                 sizeof(msg),
                 "Sandbox: %s (options: read-only | workspace-write | danger-full-access)",
                 ai_sandbox_mode_to_string(app->sandbox));
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return true;
    }
    if (strncmp(line, "/sandbox ", 9) != 0) {
        return false;
    }
    ai_sandbox_mode_t m = AI_SANDBOX_WORKSPACE_WRITE;
    if (!parse_sandbox_strict(line + 9, &m)) {
        tui_add_error_msg(
            app, "Invalid sandbox mode (expected: read-only | workspace-write | danger-full-access)");
        return true;
    }
    pico_config_requirements_t* reqs =
        (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
    if (reqs && pico_coding_requirements_load(reqs, false, NULL, 0) == 0 && reqs->loaded &&
        !pico_coding_requirements_allows_sandbox(reqs, m)) {
        char msg[256];
        snprintf(msg,
                 sizeof(msg),
                 "Sandbox mode '%s' is disallowed by requirements (%.160s)",
                 ai_sandbox_mode_to_string(m),
                 reqs->source_path);
        free(reqs);
        tui_add_error_msg(app, msg);
        return true;
    }
    free(reqs);
    pthread_mutex_lock(&app->state_lock);
    app->sandbox = m;
    pthread_mutex_unlock(&app->state_lock);
    char msg[128];
    snprintf(msg, sizeof(msg), "Sandbox mode set to: %s", ai_sandbox_mode_to_string(m));
    tui_add_system_msg(app, msg);
    return true;
}

bool
coding_tui_slash_priv_handle_approval(tui_app_t* app, const char* line)
{
    if (strcmp(line, "/approval") == 0) {
        char msg[192];
        pthread_mutex_lock(&app->state_lock);
        snprintf(msg,
                 sizeof(msg),
                 "Approval: %s (options: untrusted | on-request | on-failure | never)",
                 ai_approval_policy_to_string(app->approval));
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return true;
    }
    if (strncmp(line, "/approval ", 10) != 0) {
        return false;
    }
    ai_approval_policy_t p = AI_APPROVAL_ON_REQUEST;
    if (!parse_approval_strict(line + 10, &p)) {
        tui_add_error_msg(
            app, "Invalid approval policy (expected: untrusted | on-request | on-failure | never)");
        return true;
    }
    pico_config_requirements_t* reqs =
        (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
    if (reqs && pico_coding_requirements_load(reqs, false, NULL, 0) == 0 && reqs->loaded &&
        !pico_coding_requirements_allows_approval(reqs, p)) {
        char msg[256];
        snprintf(msg,
                 sizeof(msg),
                 "Approval policy '%s' is disallowed by requirements (%.160s)",
                 ai_approval_policy_to_string(p),
                 reqs->source_path);
        free(reqs);
        tui_add_error_msg(app, msg);
        return true;
    }
    free(reqs);
    pthread_mutex_lock(&app->state_lock);
    app->approval = p;
    pthread_mutex_unlock(&app->state_lock);
    char msg[128];
    snprintf(msg, sizeof(msg), "Approval policy set to: %s", ai_approval_policy_to_string(p));
    tui_add_system_msg(app, msg);
    return true;
}

bool
coding_tui_slash_priv_handle_fast(tui_app_t* app, const char* line)
{
    if (strcmp(line, "/fast") != 0 && strncmp(line, "/fast ", 6) != 0) {
        return false;
    }
    const char* arg = (strncmp(line, "/fast ", 6) == 0) ? (line + 6) : "";
    while (*arg == ' ' || *arg == '\t') arg++;
    if (strcmp(arg, "status") == 0) {
        char msg[128];
        pthread_mutex_lock(&app->state_lock);
        snprintf(msg,
                 sizeof(msg),
                 "Service tier: %s (options: /fast on | off | flex | status)",
                 app->service_tier[0] ? app->service_tier : "auto");
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return true;
    }
    char next_tier[16] = {0};
    if (arg[0] == '\0') {
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(app->service_tier, "fast") == 0 || strcmp(app->service_tier, "priority") == 0) {
            next_tier[0] = '\0';
        } else {
            snprintf(next_tier, sizeof(next_tier), "fast");
        }
        pthread_mutex_unlock(&app->state_lock);
    } else if (strcmp(arg, "on") == 0 || strcmp(arg, "fast") == 0) {
        snprintf(next_tier, sizeof(next_tier), "fast");
    } else if (strcmp(arg, "priority") == 0) {
        snprintf(next_tier, sizeof(next_tier), "priority");
    } else if (strcmp(arg, "flex") == 0) {
        snprintf(next_tier, sizeof(next_tier), "flex");
    } else if (strcmp(arg, "off") == 0 || strcmp(arg, "auto") == 0 || strcmp(arg, "default") == 0) {
        next_tier[0] = '\0';
    } else {
        tui_add_error_msg(app, "Usage: /fast [on | off | flex | priority | status]");
        return true;
    }
    pthread_mutex_lock(&app->state_lock);
    snprintf(app->service_tier, sizeof(app->service_tier), "%s", next_tier);
    pthread_mutex_unlock(&app->state_lock);
    coding_context_set_model_wire_opts(next_tier, NULL);
    char msg[128];
    if (strcmp(next_tier, "fast") == 0) {
        snprintf(msg, sizeof(msg), "Fast mode: ON (service_tier=fast -> wire priority)");
    } else if (next_tier[0]) {
        snprintf(msg, sizeof(msg), "Service tier set to: %s", next_tier);
    } else {
        snprintf(msg, sizeof(msg), "Fast mode: OFF (service_tier=auto)");
    }
    tui_add_system_msg(app, msg);
    return true;
}

bool
coding_tui_slash_priv_handle_review(tui_app_t* app, const char* line)
{
    if (strcmp(line, "/review") != 0 && strncmp(line, "/review ", 8) != 0) {
        return false;
    }
    if (tui_is_running(app)) {
        tui_add_system_msg(app, "Cannot /review while a task is running.");
        return true;
    }
    char* br = NULL;
    char* st = NULL;
    char* df = NULL;
    char  ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);

    if (strncmp(line, "/review ", 8) == 0 && line[8]) {
        char escaped[PATH_MAX * 2];
        char cmd[PATH_MAX * 2 + 64];
        if (!tui_shell_escape_single_quoted(line + 8, escaped, sizeof(escaped))) {
            tui_add_error_msg(app, "Ref too long for /review.");
            return true;
        }
        snprintf(cmd, sizeof(cmd), "git diff %s", escaped);
        coding_shell_result_t sres;
        coding_shell_run(ws_copy, NULL, cmd, AI_SANDBOX_READ_ONLY, false, 6000, NULL, NULL, NULL, &sres);
        df = sres.stdout_buf ? strdup(sres.stdout_buf) : strdup("");
        coding_shell_result_free(&sres);
    } else {
        coding_get_git_diff(ws_copy, &br, &st, &df);
    }
    if (!df || !df[0]) {
        tui_add_system_msg(app, "Working tree is clean (nothing to review).");
        free(br);
        free(st);
        free(df);
        return true;
    }
    sbuf_t rprompt = {0};
    sb_append(&rprompt,
              "Review the following git diff carefully. Prioritize real bugs, regressions, security issues, "
              "and edge cases. Cite file names/lines and keep findings concise.\n\n");
    if (st && st[0]) {
        sb_printf(&rprompt, "[git status]\n%s\n\n", st);
    }
    sb_append(&rprompt, "[git diff]\n```diff\n");
    size_t dlen = strlen(df);
    if (dlen > 24000) {
        sb_append_n(&rprompt, df, 24000);
        sb_append(&rprompt, "\n... (diff truncated)\n");
    } else {
        sb_append_n(&rprompt, df, dlen);
    }
    sb_append(&rprompt, "\n```\n");
    free(br);
    free(st);
    free(df);
    pthread_mutex_lock(&app->state_lock);
    if (app->sandbox != AI_SANDBOX_READ_ONLY) {
        app->saved_sandbox_before_turn = app->sandbox;
        app->sandbox = AI_SANDBOX_READ_ONLY;
        app->restore_sandbox_after_turn = true;
    }
    pthread_mutex_unlock(&app->state_lock);
    tui_start_turn(app, rprompt.data ? rprompt.data : "Review current changes.");
    sb_free(&rprompt);
    return true;
}

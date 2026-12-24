#include "cli/tui/coding_tui_priv.h"
#include "cli/config/coding_config.h"
#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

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
is_exact_slash_cmd(const char* line)
{
    static const char* const k_exact[] = {
        "/help",     "/mode",      "/approvals", "/permissions", "/effort", "/fast",
        "/plan",     "/personality", "/features", "/experimental", "/hooks",
        "/review",   "/cwd",       "/sandbox",   "/approval",    "/model",
        "/provider", "/thinking",  "/mouse",     "/retry",       "/search",    "/fetch",      "/tools",     "/image",       "/ps",       "/agents",
        "/add-dir",  "/config",    "/debug-config", "/diff",      "/worktree",  "/memories",  "/undo",        "/compact",
        "/agent",
        "/status",   "/stats",     "/cost",      "/sessions",    "/resume",
        "/fork",     "/skills",    "/mcp",       "/export",      "/copy",
        "/steer",    "/find",      "/theme",     "/statusline",
        "/init",     "/new",       "/clear",     "/exit",        "/quit",
    };
    for (size_t i = 0; i < sizeof(k_exact) / sizeof(k_exact[0]); i++) {
        if (strcmp(line, k_exact[i]) == 0) {
            return true;
        }
    }
    return false;
}

void
tui_request_cancel_active(tui_app_t* app, bool add_notice)
{
    pthread_mutex_lock(&app->state_lock);
    app->turn_cancel = true;
    pthread_cond_broadcast(&app->approval_cond);
    pthread_cond_broadcast(&app->user_input_cond);
    if (add_notice) {
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Cancelling active task...");
    }
    pthread_mutex_unlock(&app->state_lock);
    (void)coding_subagent_cancel("all", NULL, 0);
}

void
tui_handle_slash(tui_app_t* app, const char* line)
{
    if (strcmp(line, "/exit") == 0 || strcmp(line, "/quit") == 0) {
        app->quit_requested = true;
        tui_request_cancel_active(app, false);
        return;
    }
    if (strcmp(line, "/help") == 0) {
        sbuf_t b = {0};
        sb_append(&b, "Commands (type / for descriptions):\n");
        for (size_t i = 0; i < k_slash_cmd_count; i += 3) {
            if (i + 2 < k_slash_cmd_count) {
                sb_printf(&b,
                          "  %-22.22s  %-22.22s  %.22s\n",
                          k_slash_cmds[i].cmd,
                          k_slash_cmds[i + 1].cmd,
                          k_slash_cmds[i + 2].cmd);
            } else if (i + 1 < k_slash_cmd_count) {
                sb_printf(&b, "  %-22.22s  %.22s\n", k_slash_cmds[i].cmd, k_slash_cmds[i + 1].cmd);
            } else {
                sb_printf(&b, "  %s\n", k_slash_cmds[i].cmd);
            }
        }
        sb_append(&b,
                  "Syntax: !<cmd> shell  |  @path attach  |  $skill invoke\n"
                  "Keys:   Enter send · Ctrl+J nl · Shift+Tab mode · Ctrl+F find\n"
                  "        Wheel/PgUp/PgDn/Shift+↑↓ scroll · Ctrl+O expand · Alt+M mouse · Alt+R /retry");
        tui_add_system_msg(app, b.data ? b.data : "");
        sb_free(&b);
        return;
    }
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
        return;
    }
    if (strncmp(line, "/mode ", 6) == 0) {
        const char* m = line + 6;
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
            return;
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
                return;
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
        return;
    }
    if (strcmp(line, "/clear") == 0 || strcmp(line, "/new") == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /clear while a task is running. Press Ctrl+C first.");
            return;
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
        return;
    }
    if (strcmp(line, "/cwd") == 0) {
        char msg[PATH_MAX + 32];
        pthread_mutex_lock(&app->state_lock);
        snprintf(msg, sizeof(msg), "Workspace: %s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strncmp(line, "/cwd ", 5) == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot switch workspace while a task is running.");
            return;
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
        return;
    }
    if (strcmp(line, "/sandbox") == 0) {
        char msg[192];
        pthread_mutex_lock(&app->state_lock);
        snprintf(msg,
                 sizeof(msg),
                 "Sandbox: %s (options: read-only | workspace-write | danger-full-access)",
                 ai_sandbox_mode_to_string(app->sandbox));
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strncmp(line, "/sandbox ", 9) == 0) {
        ai_sandbox_mode_t m = AI_SANDBOX_WORKSPACE_WRITE;
        if (!parse_sandbox_strict(line + 9, &m)) {
            tui_add_error_msg(
                app, "Invalid sandbox mode (expected: read-only | workspace-write | danger-full-access)");
            return;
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
            return;
        }
        free(reqs);
        pthread_mutex_lock(&app->state_lock);
        app->sandbox = m;
        pthread_mutex_unlock(&app->state_lock);
        char msg[128];
        snprintf(msg, sizeof(msg), "Sandbox mode set to: %s", ai_sandbox_mode_to_string(m));
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/approval") == 0) {
        char msg[192];
        pthread_mutex_lock(&app->state_lock);
        snprintf(msg,
                 sizeof(msg),
                 "Approval: %s (options: untrusted | on-request | on-failure | never)",
                 ai_approval_policy_to_string(app->approval));
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strncmp(line, "/approval ", 10) == 0) {
        ai_approval_policy_t p = AI_APPROVAL_ON_REQUEST;
        if (!parse_approval_strict(line + 10, &p)) {
            tui_add_error_msg(
                app, "Invalid approval policy (expected: untrusted | on-request | on-failure | never)");
            return;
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
            return;
        }
        free(reqs);
        pthread_mutex_lock(&app->state_lock);
        app->approval = p;
        pthread_mutex_unlock(&app->state_lock);
        char msg[128];
        snprintf(msg, sizeof(msg), "Approval policy set to: %s", ai_approval_policy_to_string(p));
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/approvals") == 0 || strcmp(line, "/permissions") == 0) {
        tui_modal_open_approvals(app);
        return;
    }
    if (strcmp(line, "/effort") == 0) {
        tui_modal_open_effort(app);
        return;
    }
    if (strncmp(line, "/effort ", 8) == 0) {
        const char* ef = line + 8;
        if (strcmp(ef, "auto") == 0) {
            pthread_mutex_lock(&app->state_lock);
            app->reasoning_effort[0] = '\0';
            pthread_mutex_unlock(&app->state_lock);
            tui_add_system_msg(app, "Reasoning effort set to: auto");
        } else if (strcmp(ef, "minimal") == 0 || strcmp(ef, "low") == 0 ||
                   strcmp(ef, "medium") == 0 || strcmp(ef, "high") == 0 ||
                   strcmp(ef, "xhigh") == 0) {
            char msg[96];
            pthread_mutex_lock(&app->state_lock);
            snprintf(app->reasoning_effort, sizeof(app->reasoning_effort), "%s", ef);
            snprintf(msg, sizeof(msg), "Reasoning effort set to: %s", ef);
            pthread_mutex_unlock(&app->state_lock);
            tui_add_system_msg(app, msg);
        } else {
            tui_add_error_msg(app, "Invalid effort (expected: auto | minimal | low | medium | high | xhigh)");
        }
        return;
    }
    if (strcmp(line, "/fast") == 0 || strncmp(line, "/fast ", 6) == 0) {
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
            return;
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
            return;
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
        return;
    }
    if (strcmp(line, "/review") == 0 || strncmp(line, "/review ", 8) == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /review while a task is running.");
            return;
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
                return;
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
            return;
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
        return;
    }
    if (strcmp(line, "/model") == 0) {
        tui_modal_open_models(app);
        return;
    }
    if (strncmp(line, "/model ", 7) == 0) {
        const char* arg = line + 7;
        const char* slash = strchr(arg, '/');
        char        msg[256];
        pthread_mutex_lock(&app->state_lock);
        if (slash && slash > arg && slash[1]) {
            size_t plen = (size_t)(slash - arg);
            if (plen >= sizeof(app->provider)) {
                plen = sizeof(app->provider) - 1;
            }
            memcpy(app->provider, arg, plen);
            app->provider[plen] = '\0';
            snprintf(app->model, sizeof(app->model), "%s", slash + 1);
            snprintf(msg, sizeof(msg), "Provider/model set to: %s/%s", app->provider, app->model);
        } else {
            snprintf(app->model, sizeof(app->model), "%s", arg);
            snprintf(msg, sizeof(msg), "Model set to: %s", app->model);
        }
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/provider") == 0) {
        char buf[2048];
        pthread_mutex_lock(&app->state_lock);
        pico_cli_format_models_list(app->provider, app->model, buf, sizeof(buf));
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, buf);
        return;
    }
    if (strncmp(line, "/provider ", 10) == 0) {
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->provider, sizeof(app->provider), "%s", line + 10);
        pthread_mutex_unlock(&app->state_lock);
        char msg[160];
        snprintf(msg, sizeof(msg), "Provider set to: %s", line + 10);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/thinking") == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->enable_thinking = !app->enable_thinking;
        app->show_thinking = !app->show_thinking;
        bool on = app->enable_thinking;
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, on ? "Thinking mode: ON" : "Thinking mode: OFF");
        return;
    }
    if (strcmp(line, "/mouse") == 0 || strncmp(line, "/mouse ", 7) == 0) {
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(line, "/mouse on") == 0) {
            app->mouse_scroll_enabled = true;
        } else if (strcmp(line, "/mouse off") == 0) {
            app->mouse_scroll_enabled = false;
        } else {
            app->mouse_scroll_enabled = !app->mouse_scroll_enabled;
        }
        bool on = app->mouse_scroll_enabled;
        tui_sel_clear_locked(app);
        pthread_mutex_unlock(&app->state_lock);
        tui_apply_mouse_scroll_seq(on);
        tui_add_system_msg(app,
                           on ? "SGR mouse capture: ON (drag to select & auto-copy; Alt+M or /mouse off for native drag + alt-scroll)"
                              : "SGR mouse capture: OFF (native drag selection + terminal alternate-scroll enabled)");
        return;
    }
    if (strcmp(line, "/retry") == 0) {
        tui_retry_last_failed_turn(app);
        return;
    }
    if (tui_handle_slash_web_and_tools(app, line)) {
        return;
    }
    if (strcmp(line, "/image") == 0 || strncmp(line, "/image ", 7) == 0) {
        const char* arg = (strncmp(line, "/image ", 7) == 0) ? line + 7 : "";
        while (*arg == ' ') {
            arg++;
        }
        if (!arg[0]) {
            pthread_mutex_lock(&app->state_lock);
            size_t cnt = app->pending_image_count;
            pthread_mutex_unlock(&app->state_lock);
            char msg[128];
            snprintf(msg, sizeof(msg), "Attached images: %zu/%d (use /image <path> or /image clear).", cnt, AI_VISION_MAX_IMAGES);
            tui_add_system_msg(app, msg);
            return;
        }
        if (strcmp(arg, "clear") == 0) {
            pthread_mutex_lock(&app->state_lock);
            app->pending_image_count = 0;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
            tui_add_system_msg(app, "Cleared attached images.");
            return;
        }
        char resolved[PATH_MAX];
        char ierr[256] = {0};
        char ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        if (coding_resolve_path(ws_copy, arg, false, true, false, resolved, sizeof(resolved), ierr, sizeof(ierr)) != 0 ||
            access(resolved, R_OK) != 0) {
            tui_add_error_msg(app, ierr[0] ? ierr : "Image file is not readable.");
            return;
        }
        pthread_mutex_lock(&app->state_lock);
        if (app->pending_image_count >= AI_VISION_MAX_IMAGES) {
            pthread_mutex_unlock(&app->state_lock);
            tui_add_error_msg(app, "Max 3 images can be attached per turn (use /image clear).");
            return;
        }
        snprintf(app->pending_images[app->pending_image_count++], PATH_MAX, "%s", resolved);
        size_t cnt = app->pending_image_count;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        char msg[PATH_MAX + 64];
        snprintf(msg, sizeof(msg), "Attached image [%zu/%d]: %s", cnt, AI_VISION_MAX_IMAGES, resolved);
        tui_add_system_msg(app, msg);
        return;
    }
    if (tui_handle_slash_extra(app, line) || tui_handle_slash_runtime(app, line) || tui_handle_slash_ops(app, line)) {
        return;
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "Unknown command: %s (type /help)", line);
    tui_add_system_msg(app, msg);
}

void
tui_submit_input(tui_app_t* app)
{
    const char* raw = app->input.data ? app->input.data : "";
    if (raw[0] == '\0') {
        return;
    }
    char* copy = tui_expand_paste_pills(app, raw);
    tui_clear_pasted_chunks(app);
    if (!copy) {
        return;
    }
    size_t len = strlen(copy);
    while (len > 0 && (copy[len - 1] == '\n' || copy[len - 1] == '\r' || copy[len - 1] == ' ')) {
        copy[--len] = '\0';
    }
    sb_clear(&app->input);
    app->cursor = 0;
    app->hist_pos = -1;
    sb_clear(&app->hist_draft);
    app->ctrl_c_warned = false;
    app->popup_dismissed = false;
    app->popup_sel = 0;

    if (len == 0) {
        free(copy);
        return;
    }
    tui_push_history(app, copy);
    if (strncmp(copy, "/prompts:", 9) == 0) {
        char  ws_copy[PATH_MAX];
        char  pname[128] = {0};
        char  perr[256] = {0};
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        char* expanded = coding_prompts_expand(
            ws_copy, copy, pname, sizeof(pname), perr, sizeof(perr));
        if (!expanded) {
            tui_add_error_msg(app, perr[0] ? perr : "Failed to expand prompt template.");
        } else {
            char note[192];
            snprintf(note, sizeof(note), "[prompt] /prompts:%s", pname);
            tui_add_system_msg(app, note);
            if (tui_is_running(app)) {
                if (app->queued_prompt.len > 0) {
                    sb_append(&app->queued_prompt, "\n");
                }
                sb_append(&app->queued_prompt, expanded);
                app->dirty = true;
            } else {
                tui_start_turn(app, expanded);
            }
            free(expanded);
        }
    } else if (copy[0] == '/') {
        tui_handle_slash(app, copy);
    } else if (copy[0] == '!') {
        const char* cmd = copy + 1;
        while (*cmd == ' ') {
            cmd++;
        }
        if (cmd[0]) {
            tui_start_shell(app, cmd);
        }
    } else if (tui_is_running(app)) {
        if (app->queued_prompt.len > 0) {
            sb_append(&app->queued_prompt, "\n");
        }
        sb_append(&app->queued_prompt, copy);
        app->dirty = true;
    } else {
        tui_start_turn(app, copy);
    }
    free(copy);
    app->dirty = true;
}

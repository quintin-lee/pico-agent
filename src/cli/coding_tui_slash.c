#include "cli/coding_tui_priv.h"
#include "cli/coding_config.h"
#include "application/ai/config_provider.h"
#include "services/ai/coding/coding_bg_proc.h"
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
        "/help",     "/mode",      "/approvals", "/permissions", "/effort",
        "/plan",     "/personality", "/features", "/experimental", "/hooks",
        "/review",   "/cwd",       "/sandbox",   "/approval",    "/model",
        "/provider", "/thinking",  "/mouse",     "/retry",       "/search",    "/image",       "/ps",       "/agents",
        "/add-dir",  "/config",    "/debug-config", "/diff",      "/undo",        "/compact",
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
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(m, "plan") == 0) {
            app->sandbox = AI_SANDBOX_READ_ONLY;
            app->approval = AI_APPROVAL_ON_REQUEST;
            app->plan_mode = true;
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Mode set to PLAN (read-only + on-request)");
        } else if (strcmp(m, "edit") == 0) {
            app->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            app->approval = AI_APPROVAL_ON_REQUEST;
            app->plan_mode = false;
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Mode set to EDIT (workspace-write + on-request)");
        } else if (strcmp(m, "auto") == 0 || strcmp(m, "yolo") == 0) {
            app->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            app->approval = AI_APPROVAL_NEVER;
            app->plan_mode = false;
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Mode set to AUTO (workspace-write + never)");
        } else {
            tui_add_entry_locked(app, ENTRY_ERROR, "Error", "Unknown mode (expected: plan | edit | auto)");
        }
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
        csilk_json_free(app->history);
        app->history = csilk_json_array();
        ai_approval_session_cache_clear(&app->approval_cache);
        pico_undo_stack_clear(&app->undo_stack);
        coding_subagent_close("all", NULL, 0);
        pico_cli_session_generate_id(app->session_id, sizeof(app->session_id));
        app->session_prompt_tokens = 0;
        app->last_prompt_tokens = 0;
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
        } else if (strcmp(ef, "low") == 0 || strcmp(ef, "medium") == 0 || strcmp(ef, "high") == 0) {
            char msg[96];
            pthread_mutex_lock(&app->state_lock);
            snprintf(app->reasoning_effort, sizeof(app->reasoning_effort), "%s", ef);
            snprintf(msg, sizeof(msg), "Reasoning effort set to: %s", ef);
            pthread_mutex_unlock(&app->state_lock);
            tui_add_system_msg(app, msg);
        } else {
            tui_add_error_msg(app, "Invalid effort (expected: auto | low | medium | high)");
        }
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
        pthread_mutex_unlock(&app->state_lock);
        tui_apply_mouse_scroll_seq(on);
        tui_add_system_msg(app,
                           on ? "SGR mouse capture: ON (hold Shift+drag to select; Alt+M or /mouse off for native drag + alt-scroll)"
                              : "SGR mouse capture: OFF (native drag selection + terminal alternate-scroll enabled)");
        return;
    }
    if (strcmp(line, "/retry") == 0) {
        tui_retry_last_failed_turn(app);
        return;
    }
    if (strcmp(line, "/search") == 0 || strncmp(line, "/search ", 8) == 0) {
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(line, "/search on") == 0) {
            app->enable_web_search = true;
        } else if (strcmp(line, "/search off") == 0) {
            app->enable_web_search = false;
        } else {
            app->enable_web_search = !app->enable_web_search;
        }
        bool on = app->enable_web_search;
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, on ? "Web search: ON (web_search + fetch_webpage enabled)" : "Web search: OFF");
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
    if (strcmp(line, "/ps") == 0 || strncmp(line, "/ps ", 4) == 0) {
        if (strncmp(line, "/ps stop ", 9) == 0) {
            const char* target = line + 9;
            if (strcmp(target, "all") == 0) {
                coding_bg_proc_stop_all();
                tui_add_system_msg(app, "Stopped all background processes.");
            } else {
                int  ec = -1;
                char perr[256] = {0};
                if (coding_bg_proc_stop(target, &ec, perr, sizeof(perr)) == 0) {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "Stopped background process %s (exit %d).", target, ec);
                    tui_add_system_msg(app, msg);
                } else {
                    tui_add_error_msg(app, perr[0] ? perr : "Failed to stop process.");
                }
            }
            return;
        }
        coding_bg_proc_info_t infos[8];
        size_t                n = coding_bg_proc_list(infos, 8);
        if (n == 0) {
            tui_add_system_msg(app, "No background processes.");
        } else {
            sbuf_t b = {0};
            sb_printf(&b, "Background processes (%zu):\n", n);
            for (size_t i = 0; i < n; i++) {
                sb_printf(&b,
                          "  %s  pid=%d  %s  %s\n",
                          infos[i].proc_id,
                          (int)infos[i].pid,
                          infos[i].running ? "running" : "exited",
                          infos[i].command);
            }
            sb_append(&b, "Use /ps stop <id|all> to terminate.");
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
        }
        return;
    }
    if (strcmp(line, "/agents") == 0 || strncmp(line, "/agents ", 8) == 0) {
        const char* arg = (strncmp(line, "/agents ", 8) == 0) ? line + 8 : "";
        while (*arg == ' ') {
            arg++;
        }
        if (strcmp(arg, "auto") == 0 || strncmp(arg, "auto ", 5) == 0) {
            const char* m = (strncmp(arg, "auto ", 5) == 0) ? arg + 5 : "";
            while (*m == ' ') {
                m++;
            }
            if (!m[0]) {
                char cur[16];
                pthread_mutex_lock(&app->state_lock);
                snprintf(cur,
                         sizeof(cur),
                         "%s",
                         app->subagent_auto_mode[0] ? app->subagent_auto_mode : "auto");
                pthread_mutex_unlock(&app->state_lock);
                char msg[96];
                snprintf(msg, sizeof(msg), "Subagent auto_mode: %s (off | auto | aggressive)", cur);
                tui_add_system_msg(app, msg);
                return;
            }
            if (!coding_subagent_auto_mode_is_valid(m)) {
                tui_add_error_msg(app, "Invalid auto mode. Use: off | auto | aggressive");
                return;
            }
            coding_subagent_auto_mode_t parsed = coding_subagent_auto_mode_from_string(m);
            const char*                 norm = coding_subagent_auto_mode_to_string(parsed);
            char                        serr[256] = {0};
            if (pico_coding_config_set_subagent_auto_mode(norm, false, NULL, serr, sizeof(serr)) != 0) {
                tui_add_error_msg(app, serr[0] ? serr : "Failed to save subagents.auto_mode.");
                return;
            }
            pthread_mutex_lock(&app->state_lock);
            snprintf(app->subagent_auto_mode, sizeof(app->subagent_auto_mode), "%s", norm);
            pthread_mutex_unlock(&app->state_lock);
            coding_subagent_set_auto_mode(parsed);
            char msg[96];
            snprintf(msg, sizeof(msg), "Subagent auto_mode updated to: %s", norm);
            tui_add_system_msg(app, msg);
            return;
        }
        if (strncmp(arg, "route ", 6) == 0) {
            const char* task_txt = arg + 6;
            while (*task_txt == ' ') {
                task_txt++;
            }
            if (!task_txt[0]) {
                tui_add_error_msg(app, "Usage: /agents route <task>");
                return;
            }
            char                 ws_copy[PATH_MAX];
            char                 am_copy[16];
            ai_sandbox_mode_t    sb_copy;
            ai_approval_policy_t ap_copy;
            size_t               hcnt = 0;
            size_t               est_tok = 0;
            int                  cw = 0;
            pthread_mutex_lock(&app->state_lock);
            snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
            snprintf(am_copy,
                     sizeof(am_copy),
                     "%s",
                     app->subagent_auto_mode[0] ? app->subagent_auto_mode : "auto");
            sb_copy = app->sandbox;
            ap_copy = app->approval;
            hcnt = app->history ? csilk_json_array_size(app->history) : 0;
            est_tok = app->history ? coding_compact_estimate_history_tokens(app->history) : 0;
            cw = coding_compact_resolve_context_window_for_model(app->context_window, app->model);
            pthread_mutex_unlock(&app->state_lock);

            coding_subagent_route_input_t rin = {
                .workspace_root = ws_copy,
                .user_prompt = task_txt,
                .parent_sandbox = sb_copy,
                .parent_approval = ap_copy,
                .auto_mode = coding_subagent_auto_mode_from_string(am_copy),
                .history_msg_count = hcnt,
                .estimated_context_tokens = est_tok,
                .context_window = cw,
                .subagent_depth = 0,
            };
            coding_subagent_route_t route;
            coding_subagent_route_task(&rin, &route);
            sbuf_t b = {0};
            sb_printf(&b,
                      "Route preview (auto_mode=%s):\n"
                      "  delegate: %s  strategy=%s  confidence=%d%%\n"
                      "  role:     %s%s%s  mode=%s  write_capable=%s\n"
                      "  signals:  %s\n"
                      "  reason:   %s",
                      am_copy,
                      route.should_delegate ? "yes" : "no",
                      coding_subagent_strategy_to_string(route.strategy),
                      route.confidence,
                      route.recommended_role,
                      route.secondary_role[0] ? " + " : "",
                      route.secondary_role[0] ? route.secondary_role : "",
                      ai_sandbox_mode_to_string(route.recommended_mode),
                      route.write_capable ? "yes" : "no",
                      route.matched_signals[0] ? route.matched_signals : "-",
                      route.reason);
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
            return;
        }
        if (strcmp(arg, "defs") == 0) {
            char ws_copy[PATH_MAX];
            pthread_mutex_lock(&app->state_lock);
            snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
            pthread_mutex_unlock(&app->state_lock);
            coding_subagent_def_t defs[32];
            size_t                dn = coding_subagent_discover_defs(ws_copy, defs, 32);
            sbuf_t                b = {0};
            sb_printf(&b, "Available agent definitions (%zu):\n", dn);
            for (size_t i = 0; i < dn; i++) {
                sb_printf(&b,
                          "  %-12s [%s, %s%s] %s\n",
                          defs[i].name,
                          defs[i].source,
                          ai_sandbox_mode_to_string(defs[i].mode),
                          defs[i].auto_invoke ? "" : ", manual",
                          defs[i].description);
                if (defs[i].when_to_use[0]) {
                    sb_printf(&b, "    when: %s\n", defs[i].when_to_use);
                }
                if (defs[i].triggers[0] && strcmp(defs[i].source, "builtin") != 0) {
                    sb_printf(&b, "    triggers: %s\n", defs[i].triggers);
                }
            }
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
            return;
        }
        if (strncmp(arg, "stop ", 5) == 0) {
            const char* target = arg + 5;
            while (*target == ' ') {
                target++;
            }
            char serr[256] = {0};
            if (coding_subagent_close(target, serr, sizeof(serr)) == 0) {
                char msg[160];
                snprintf(msg, sizeof(msg), "Closed subagent(s): %s", target);
                tui_add_system_msg(app, msg);
            } else {
                tui_add_error_msg(app, serr[0] ? serr : "Failed to close subagent.");
            }
            return;
        }
        if (strncmp(arg, "inspect ", 8) == 0) {
            const char* target = arg + 8;
            while (*target == ' ') {
                target++;
            }
            coding_subagent_info_t info;
            char*                  summary = NULL;
            char*                  log = NULL;
            if (coding_subagent_get(target, &info, &summary, &log) != 0) {
                tui_add_error_msg(app, "Subagent not found.");
                return;
            }
            sbuf_t b = {0};
            sb_printf(&b,
                      "Agent:   %s (%s, %s, %s)\n"
                      "Task:    %s\n"
                      "Stats:   %d turn(s), %d iter(s), %d tool(s), %d tok\n",
                      info.agent_id,
                      info.role,
                      coding_subagent_status_to_string(info.status),
                      ai_sandbox_mode_to_string(info.sandbox_mode),
                      info.task_preview,
                      info.turns_completed,
                      info.iterations_done,
                      info.tool_calls_count,
                      info.total_tokens);
            if (info.error[0]) {
                sb_printf(&b, "Error:   %s\n", info.error);
            }
            if (summary && summary[0]) {
                sb_printf(&b, "\nSummary:\n%s\n", summary);
            }
            if (log && log[0]) {
                sb_printf(&b, "\nLog:\n%s", log);
            }
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
            free(summary);
            free(log);
            return;
        }
        coding_subagent_info_t infos[CODING_SUBAGENT_MAX_SLOTS];
        size_t                 n = coding_subagent_list(infos, CODING_SUBAGENT_MAX_SLOTS);
        char                   am_cur[16];
        pthread_mutex_lock(&app->state_lock);
        snprintf(am_cur,
                 sizeof(am_cur),
                 "%s",
                 app->subagent_auto_mode[0] ? app->subagent_auto_mode : "auto");
        pthread_mutex_unlock(&app->state_lock);
        if (n == 0) {
            char msg[160];
            snprintf(msg,
                     sizeof(msg),
                     "No active or recent subagents (auto_mode=%s). Use /agents defs, /agents auto <mode>, or /agents route <task>.",
                     am_cur);
            tui_add_system_msg(app, msg);
        } else {
            sbuf_t b = {0};
            sb_printf(&b, "Subagents (%zu, auto_mode=%s):\n", n, am_cur);
            for (size_t i = 0; i < n; i++) {
                sb_printf(&b,
                          "  %s  %-10s  %-9s  %dT/%dI/%dtok  %s%s\n",
                          infos[i].agent_id,
                          infos[i].role,
                          coding_subagent_status_to_string(infos[i].status),
                          infos[i].turns_completed,
                          infos[i].iterations_done,
                          infos[i].total_tokens,
                          infos[i].current_tool[0] ? "-> " : "",
                          infos[i].current_tool[0] ? infos[i].current_tool : infos[i].task_preview);
            }
            sb_append(&b, "Use /agents inspect <id>, /agents stop <id|all>, /agents auto <mode>, /agents route <task>, or /agents defs.");
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
        }
        return;
    }
    if (strncmp(line, "/add-dir ", 9) == 0) {
        const char* darg = line + 9;
        while (*darg == ' ') {
            darg++;
        }
        char        real[PATH_MAX];
        struct stat st;
        if (!darg[0] || !realpath(darg, real) || stat(real, &st) != 0 || !S_ISDIR(st.st_mode)) {
            tui_add_error_msg(app, "Directory does not exist.");
            return;
        }
        pthread_mutex_lock(&app->state_lock);
        bool exists = false;
        for (size_t i = 0; i < app->extra_writable_dir_count; i++) {
            if (strcmp(app->extra_writable_dirs[i], real) == 0) {
                exists = true;
                break;
            }
        }
        if (!exists && app->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS) {
            snprintf(app->extra_writable_dirs[app->extra_writable_dir_count++], PATH_MAX, "%s", real);
            char msg[PATH_MAX + 64];
            snprintf(msg, sizeof(msg), "Added writable directory: %s", real);
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
        } else if (exists) {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Directory already in extra writable dirs.");
        } else {
            tui_add_entry_locked(app, ENTRY_ERROR, "Error", "Max extra writable directories reached.");
        }
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    if (strcmp(line, "/config") == 0) {
        char ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        pico_coding_config_t cfg;
        pico_coding_config_load(ws_copy, NULL, &cfg);
        ai_shell_env_policy_t ep;
        coding_shell_env_policy_get(&ep);
        ai_exec_policy_rule_t rules[AI_MAX_EXEC_POLICY_RULES];
        size_t                rcnt = coding_exec_policy_get_rules(rules, AI_MAX_EXEC_POLICY_RULES);
        char                  msg[1280];
        pthread_mutex_lock(&app->state_lock);
        snprintf(msg,
                 sizeof(msg),
                 "Provider/Model:   %s / %s (effort: %s)\n"
                 "Sandbox/Approval: %s / %s (%s, net: %s)\n"
                 "Web search:       %s | Auto-compact: %d%% | Bell: %s | Mouse: %s\n"
                 "Max turns:        %d\n"
                 "Env policy:       %s | ExecPolicy rules: %zu | History: %s\n"
                 "Verbosity:        %s | Doc budget: %d bytes\n"
                 "Notify hook:      %s\n"
                 "Extra write dirs: %zu",
                 app->provider[0] ? app->provider : "(default)",
                 app->model[0] ? app->model : "(default)",
                 app->reasoning_effort[0] ? app->reasoning_effort : "auto",
                 ai_sandbox_mode_to_string(app->sandbox),
                 ai_approval_policy_to_string(app->approval),
                 tui_sandbox_backend_label(app),
                 (cfg.has_sandbox_network && cfg.sandbox_network_access) ? "allow" : "blocked",
                 app->enable_web_search ? "on" : "off",
                 app->auto_compact_pct > 0 ? app->auto_compact_pct : 0,
                 app->enable_bell ? "on" : "off",
                 app->mouse_scroll_enabled ? "on" : "off",
                 app->max_turns > 0 ? app->max_turns : AI_CODING_DEFAULT_MAX_TURNS,
                 ai_env_policy_mode_to_string(ep.mode),
                 rcnt,
                 app->history_disabled ? "none" : "save-all",
                 cfg.model_verbosity[0] ? cfg.model_verbosity : "default",
                 cfg.project_doc_max_bytes > 0 ? cfg.project_doc_max_bytes : 32768,
                 app->notify_cmd[0] ? app->notify_cmd : "(none)",
                 app->extra_writable_dir_count);
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/debug-config") == 0) {
        char ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);

        pico_coding_config_t cfg;
        pico_coding_config_load(ws_copy, NULL, &cfg);
        sbuf_t b = {0};
        sb_printf(&b, "Workspace: %s\n", ws_copy);
        sb_printf(&b,
                  "Trust:     %s (restricted: %s)\n",
                  cfg.workspace_trust_level[0] ? cfg.workspace_trust_level : "unset",
                  cfg.workspace_trust_restricted ? "yes" : "no");
        sb_append(&b, "Config layers:\n");
        const char* env_ph = getenv("PICO_AGENT_HOME");
        const char* home = getenv("HOME");
        char        ph[PATH_MAX] = {0};
        if (env_ph && env_ph[0]) {
            snprintf(ph, sizeof(ph), "%s", env_ph);
        } else if (home && home[0]) {
            snprintf(ph, sizeof(ph), "%s/.pico-agent", home);
        }
        char lpath[PATH_MAX + 64];
        if (!env_ph && home && home[0]) {
            snprintf(lpath, sizeof(lpath), "%s/.codex/config.toml", home);
            sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
        }
        if (ph[0]) {
            snprintf(lpath, sizeof(lpath), "%s/config.toml", ph);
            sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
            snprintf(lpath, sizeof(lpath), "%s/config.json", ph);
            sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
        }
        snprintf(lpath, sizeof(lpath), "%s/.codex/config.toml", ws_copy);
        sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
        snprintf(lpath, sizeof(lpath), "%s/.pico-agent/config.toml", ws_copy);
        sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
        snprintf(lpath, sizeof(lpath), "%s/.pico-agent/config.json", ws_copy);
        sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);

        coding_local_mcp_server_info_t mcps[32];
        size_t                         mcp_cnt = coding_local_mcp_list_servers(ws_copy, mcps, 32);
        char                           inst_paths[34][PATH_MAX];
        size_t                         inst_cnt = coding_discover_instruction_files(ws_copy, inst_paths, 34);
        sb_printf(&b,
                  "Policy:    backend=%s (landlock abi=%d) | net=%s | mouse=%s | history=%s | verbosity=%s | doc_max=%d\n"
                  "Counts:    rules=%zu | hooks=%zu | mcp_servers=%zu | instructions=%zu\n",
                  tui_sandbox_backend_label(app),
                  app->landlock_abi,
                  (cfg.has_sandbox_network && cfg.sandbox_network_access) ? "allow" : "blocked",
                  cfg.tui_mouse_scroll ? "on" : "off",
                  cfg.history_disabled ? "none" : "save-all",
                  cfg.model_verbosity[0] ? cfg.model_verbosity : "default",
                  cfg.project_doc_max_bytes > 0 ? cfg.project_doc_max_bytes : 32768,
                  cfg.exec_rule_count,
                  coding_hooks_total_count(),
                  mcp_cnt,
                  inst_cnt);
        sb_append(&b, "Instruction files:\n");
        if (inst_cnt == 0) {
            sb_append(&b, "  (none)");
        } else {
            for (size_t i = 0; i < inst_cnt; i++) {
                sb_printf(&b, "  - %s%s", inst_paths[i], i + 1 < inst_cnt ? "\n" : "");
            }
        }
        tui_add_system_msg(app, b.data ? b.data : "");
        sb_free(&b);
        return;
    }
    if (tui_handle_slash_ops(app, line)) {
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

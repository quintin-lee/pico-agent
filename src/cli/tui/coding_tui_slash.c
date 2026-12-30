#include "cli/tui/coding_tui_slash_priv.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool
handle_image_slash(tui_app_t* app, const char* line)
{
    if (strcmp(line, "/image") != 0 && strncmp(line, "/image ", 7) != 0) {
        return false;
    }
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
        return true;
    }
    if (strcmp(arg, "clear") == 0) {
        pthread_mutex_lock(&app->state_lock);
        tui_clip_image_clear_pasted_locked(app);
        app->pending_image_count = 0;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, "Cleared attached images.");
        return true;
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
        return true;
    }
    pthread_mutex_lock(&app->state_lock);
    if (app->pending_image_count >= AI_VISION_MAX_IMAGES) {
        pthread_mutex_unlock(&app->state_lock);
        tui_add_error_msg(app, "Max 3 images can be attached per turn (use /image clear).");
        return true;
    }
    snprintf(app->pending_images[app->pending_image_count], PATH_MAX, "%s", resolved);
    app->pending_image_pasted[app->pending_image_count] = false; /* user file: never auto-removed */
    app->pending_image_count++;
    size_t cnt = app->pending_image_count;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    char msg[PATH_MAX + 64];
    snprintf(msg, sizeof(msg), "Attached image [%zu/%d]: %s", cnt, AI_VISION_MAX_IMAGES, resolved);
    tui_add_system_msg(app, msg);
    return true;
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
                  "Keys:   Enter send · Ctrl+J nl · Shift+Tab mode · Ctrl+F find · Ctrl+Y copy\n"
                  "        Wheel/PgUp/PgDn/Shift+↑↓ scroll · Ctrl+O expand · Alt+M mouse · Alt+R /retry");
        tui_add_system_msg(app, b.data ? b.data : "");
        sb_free(&b);
        return;
    }
    if (coding_tui_slash_priv_handle_mode(app, line) ||
        coding_tui_slash_priv_handle_clear(app, line) ||
        coding_tui_slash_priv_handle_cwd(app, line) ||
        coding_tui_slash_priv_handle_sandbox(app, line) ||
        coding_tui_slash_priv_handle_approval(app, line)) {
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
    if (coding_tui_slash_priv_handle_fast(app, line) ||
        coding_tui_slash_priv_handle_review(app, line)) {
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
    if (tui_handle_slash_web_and_tools(app, line) ||
        handle_image_slash(app, line) ||
        tui_handle_slash_extra(app, line) ||
        tui_handle_slash_runtime(app, line) ||
        tui_handle_slash_ops(app, line)) {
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

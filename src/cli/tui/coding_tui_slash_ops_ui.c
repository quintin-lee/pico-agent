#include "cli/tui/coding_tui_slash_ops_priv.h"
#include "cli/config/coding_config.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

bool
coding_tui_slash_ops_priv_handle_ui(tui_app_t* app, const char* line)
{
    if (strcmp(line, "/theme") == 0) {
        tui_modal_open_theme(app);
        return true;
    }
    if (strncmp(line, "/theme ", 7) == 0) {
        const char* t = line + 7;
        while (*t == ' ' || *t == '\t') {
            t++;
        }
        if (strcmp(t, "list") == 0) {
            size_t             cnt = 0;
            const tui_theme_t* list = tui_theme_list(&cnt);
            const char*        cur = tui_theme_get(app->theme)->name;
            sbuf_t             b = {0};
            sb_printf(&b, "Built-in themes (%zu):\n", cnt);
            for (size_t i = 0; i < cnt; i++) {
                bool active = (strcmp(cur, list[i].name) == 0);
                sb_printf(&b,
                          "  %s %-11s %s%s",
                          active ? "*" : " ",
                          list[i].name,
                          list[i].desc,
                          (i + 1 < cnt) ? "\n" : "");
            }
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
            return true;
        }
        const char* canonical = tui_theme_normalize(t);
        if (!canonical) {
            char names[256];
            tui_theme_format_names(names, sizeof(names), "|");
            char msg[320];
            snprintf(msg, sizeof(msg), "Usage: /theme [%s|list]", names);
            tui_add_system_msg(app, msg);
            return true;
        }
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->theme, sizeof(app->theme), "%s", canonical);
        pthread_mutex_unlock(&app->state_lock);
        char err[256] = {0};
        (void)pico_coding_config_set_key("tui_theme", canonical, false, NULL, err, sizeof(err));
        char msg[96];
        snprintf(msg, sizeof(msg), "Theme set to '%s'.", canonical);
        tui_add_system_msg(app, msg);
        return true;
    }
    if (strcmp(line, "/statusline") == 0) {
        tui_modal_open_statusline(app);
        return true;
    }
    if (strncmp(line, "/statusline ", 12) == 0) {
        const char* s = line + 12;
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        char msg[128];
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(s, "git") == 0) {
            app->status_show_git = !app->status_show_git;
            snprintf(msg, sizeof(msg), "Statusline git: %s", app->status_show_git ? "on" : "off");
        } else if (strcmp(s, "tokens") == 0) {
            app->status_show_tokens = !app->status_show_tokens;
            snprintf(msg, sizeof(msg), "Statusline tokens: %s", app->status_show_tokens ? "on" : "off");
        } else if (strcmp(s, "effort") == 0) {
            app->status_show_effort = !app->status_show_effort;
            snprintf(msg, sizeof(msg), "Statusline effort: %s", app->status_show_effort ? "on" : "off");
        } else if (strcmp(s, "reset") == 0) {
            app->status_show_git = true;
            app->status_show_tokens = true;
            app->status_show_effort = true;
            snprintf(msg, sizeof(msg), "Statusline reset to all segments enabled.");
        } else {
            snprintf(msg, sizeof(msg), "Usage: /statusline [git|tokens|effort|reset]");
        }
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return true;
    }
    if (strcmp(line, "/find") == 0) {
        tui_modal_open_find(app);
        return true;
    }
    if (strncmp(line, "/find ", 6) == 0) {
        const char* q = line + 6;
        while (*q == ' ' || *q == '\t') {
            q++;
        }
        if (!q[0]) {
            tui_modal_open_find(app);
            return true;
        }
        size_t hits = 0;
        size_t last_idx = 0;
        pthread_mutex_lock(&app->state_lock);
        for (size_t i = 0; i < app->entry_count; i++) {
            const tui_entry_t* e = &app->entries[i];
            if ((e->title[0] && strcasestr(e->title, q) != NULL) ||
                (e->text.data && strcasestr(e->text.data, q) != NULL) ||
                (e->output.data && strcasestr(e->output.data, q) != NULL)) {
                hits++;
                last_idx = i;
            }
        }
        pthread_mutex_unlock(&app->state_lock);
        char msg[256];
        snprintf(msg, sizeof(msg), "Found %zu match(es) for '%.120s'.", hits, q);
        tui_add_system_msg(app, msg);
        if (hits > 0) {
            pthread_mutex_lock(&app->state_lock);
            app->scroll_target_entry = (int)last_idx;
            snprintf(app->find_status, sizeof(app->find_status), "%s", msg);
            pthread_mutex_unlock(&app->state_lock);
            app->dirty = true;
        }
        return true;
    }
    if (strncmp(line, "/steer ", 7) == 0) {
        const char* msg = line + 7;
        while (*msg == ' ' || *msg == '\t') {
            msg++;
        }
        if (!msg[0]) {
            tui_add_system_msg(app, "Usage: /steer <instruction>");
            return true;
        }
        if (tui_is_running(app)) {
            pthread_mutex_lock(&app->state_lock);
            if (app->steer_prompt.len > 0) {
                sb_append(&app->steer_prompt, "\n");
            }
            sb_append(&app->steer_prompt, msg);
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
            tui_add_system_msg(app, "Steer message queued for next tool boundary.");
        } else {
            tui_start_turn(app, msg);
        }
        return true;
    }
    if (strcmp(line, "/hooks") == 0) {
        ai_coding_hooks_t hk;
        coding_hooks_get(&hk);
        bool   en = coding_hooks_is_enabled();
        sbuf_t b = {0};
        sb_printf(&b, "Lifecycle hooks: %s\n", en ? "enabled" : "disabled");
        sb_printf(&b, "  SessionStart     (%zu)\n", hk.session_start_count);
        for (size_t i = 0; i < hk.session_start_count; i++) {
            sb_printf(&b, "    - %s\n", hk.session_start[i]);
        }
        sb_printf(&b, "  UserPromptSubmit (%zu)\n", hk.user_prompt_submit_count);
        for (size_t i = 0; i < hk.user_prompt_submit_count; i++) {
            sb_printf(&b, "    - %s\n", hk.user_prompt_submit[i]);
        }
        sb_printf(&b, "  PreToolUse       (%zu)\n", hk.pre_tool_use_count);
        for (size_t i = 0; i < hk.pre_tool_use_count; i++) {
            if (hk.pre_tool_matchers[i][0]) {
                sb_printf(&b, "    - [%s] %s\n", hk.pre_tool_matchers[i], hk.pre_tool_use[i]);
            } else {
                sb_printf(&b, "    - %s\n", hk.pre_tool_use[i]);
            }
        }
        sb_printf(&b, "  PostToolUse      (%zu)\n", hk.post_tool_use_count);
        for (size_t i = 0; i < hk.post_tool_use_count; i++) {
            if (hk.post_tool_matchers[i][0]) {
                sb_printf(&b, "    - [%s] %s\n", hk.post_tool_matchers[i], hk.post_tool_use[i]);
            } else {
                sb_printf(&b, "    - %s\n", hk.post_tool_use[i]);
            }
        }
        sb_printf(&b, "  Stop             (%zu)\n", hk.stop_count);
        for (size_t i = 0; i < hk.stop_count; i++) {
            sb_printf(&b, "    - %s\n", hk.stop[i]);
        }
        sb_printf(&b, "  PreCompact       (%zu)\n", hk.pre_compact_count);
        for (size_t i = 0; i < hk.pre_compact_count; i++) {
            sb_printf(&b, "    - %s\n", hk.pre_compact[i]);
        }
        sb_printf(&b, "  PostCompact      (%zu)\n", hk.post_compact_count);
        for (size_t i = 0; i < hk.post_compact_count; i++) {
            sb_printf(&b, "    - %s\n", hk.post_compact[i]);
        }
        sb_append(&b, "  Note: workspace hooks are ignored when workspace trust_level is restricted.");
        tui_add_system_msg(app, b.data ? b.data : "No hooks configured.");
        sb_free(&b);
        return true;
    }
    if (strcmp(line, "/mcp") == 0) {
        tui_modal_open_mcp(app);
        return true;
    }
    return false;
}

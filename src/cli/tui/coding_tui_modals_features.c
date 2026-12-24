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

void
tui_modal_fill_features(tui_app_t* app, int keep_sel)
{
    bool f_ws = false, f_ac = false, f_bl = false, f_th = false, f_ms = false, f_sa = true, f_mem = true;
    pthread_mutex_lock(&app->state_lock);
    f_ws = app->enable_web_search;
    f_ac = (app->auto_compact_pct >= 0);
    f_bl = app->enable_bell;
    f_th = app->enable_thinking;
    f_ms = app->mouse_scroll_enabled;
    f_sa = app->enable_subagents;
    f_mem = app->enable_memories;
    pthread_mutex_unlock(&app->state_lock);
    bool f_hk = coding_hooks_is_enabled();
    bool f_mp = coding_local_mcp_is_pool_enabled();
    bool f_lsp = coding_lsp_is_enabled();

    app->modal_count = 0;
    app->modal_kind = MODAL_FEATURES;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Feature Flags (Space/Enter toggle, Esc close)");

    tui_modal_push(app,
                   f_ws ? "[x] web_search" : "[ ] web_search",
                   f_ws ? "web_search & fetch_webpage enabled" : "Enable web_search & fetch_webpage tools",
                   "web_search",
                   "",
                   f_ws);
    tui_modal_push(app,
                   f_hk ? "[x] hooks" : "[ ] hooks",
                   "Run PreToolUse/PostToolUse/Stop lifecycle hooks",
                   "hooks",
                   "",
                   f_hk);
    tui_modal_push(app,
                   f_mp ? "[x] mcp_pool" : "[ ] mcp_pool",
                   "Reuse persistent stdio MCP subprocesses",
                   "mcp_pool",
                   "",
                   f_mp);
    tui_modal_push(app,
                   f_lsp ? "[x] lsp" : "[ ] lsp",
                   "Semantic code navigation & post-patch diagnostics via LSP",
                   "lsp",
                   "",
                   f_lsp);
    tui_modal_push(app,
                   f_ac ? "[x] auto_compact" : "[ ] auto_compact",
                   "Auto-compact history near context threshold",
                   "auto_compact",
                   "",
                   f_ac);
    tui_modal_push(app,
                   f_bl ? "[x] bell" : "[ ] bell",
                   "Ring terminal bell on turn completion",
                   "bell",
                   "",
                   f_bl);
    tui_modal_push(app,
                   f_th ? "[x] thinking" : "[ ] thinking",
                   "Enable reasoning/thinking output by default",
                   "thinking",
                   "",
                   f_th);
    tui_modal_push(app,
                   f_sa ? "[x] subagents" : "[ ] subagents",
                   "Enable delegate_task & async subagent tools",
                   "subagents",
                   "",
                   f_sa);
    tui_modal_push(app,
                   f_mem ? "[x] memories" : "[ ] memories",
                   "Enable local cross-session /memories and memory tools",
                   "memories",
                   "",
                   f_mem);
    tui_modal_push(app,
                   f_ms ? "[x] mouse_scroll" : "[ ] mouse_scroll",
                   "Mouse wheel scrolling (Alt+M to toggle for drag select)",
                   "mouse_scroll",
                   "",
                   f_ms);
    if (keep_sel >= 0 && (size_t)keep_sel < app->modal_count) {
        app->modal_sel = keep_sel;
    } else {
        app->modal_sel = 0;
    }
    app->dirty = true;
}

void
tui_modal_open_theme(tui_app_t* app)
{
    size_t             cnt = 0;
    const tui_theme_t* list = tui_theme_list(&cnt);
    const char*        cur = tui_theme_get(app->theme)->name;

    app->modal_count = 0;
    app->modal_kind = MODAL_THEME;
    app->modal_filterable = true;
    sb_clear(&app->modal_filter);
    snprintf(app->theme_before_modal, sizeof(app->theme_before_modal), "%s", app->theme);
    snprintf(app->modal_title,
             sizeof(app->modal_title),
             "Select Theme (↑/↓ preview · Enter apply · Esc cancel)");

    int active_idx = 0;
    for (size_t i = 0; i < cnt; i++) {
        bool active = (strcmp(cur, list[i].name) == 0);
        if (active) {
            active_idx = (int)i;
        }
        tui_modal_push(app,
                       list[i].name,
                       list[i].desc,
                       list[i].name,
                       list[i].is_light ? "light" : (list[i].is_mono ? "mono" : "dark"),
                       active);
    }
    app->modal_sel = active_idx;
    app->modal_scroll = active_idx >= 8 ? active_idx - 7 : 0;
    app->dirty = true;
}

void
tui_modal_open_statusline(tui_app_t* app)
{
    app->modal_count = 0;
    app->modal_kind = MODAL_STATUSLINE;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Statusline Segments (Space/Enter toggle, Esc close)");
    tui_modal_push(app, app->status_show_git ? "[x] git" : "[ ] git", "Show git branch and dirty count in header", "git", "", app->status_show_git);
    tui_modal_push(app, app->status_show_tokens ? "[x] tokens" : "[ ] tokens", "Show tool/token/cost stats in footer", "tokens", "", app->status_show_tokens);
    tui_modal_push(app, app->status_show_effort ? "[x] effort" : "[ ] effort", "Show reasoning effort tag in header", "effort", "", app->status_show_effort);
    app->modal_sel = 0;
    app->modal_scroll = 0;
    app->dirty = true;
}

void
tui_modal_open_find(tui_app_t* app)
{
    app->modal_count = 0;
    app->modal_kind = MODAL_FIND;
    app->modal_filterable = true;
    sb_clear(&app->modal_filter);
    snprintf(app->modal_title, sizeof(app->modal_title), "Search Transcript (type to filter, Esc close)");
    pthread_mutex_lock(&app->state_lock);
    for (size_t i = app->entry_count; i > 0 && app->modal_count < 120; i--) {
        const tui_entry_t* e = &app->entries[i - 1];
        if (!e->text.data || !e->text.data[0]) {
            continue;
        }
        char preview[180];
        size_t plen = e->text.len < 160 ? e->text.len : 160;
        size_t p = 0;
        for (size_t k = 0; k < plen && p + 1 < sizeof(preview); k++) {
            char c = e->text.data[k];
            preview[p++] = (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
        }
        preview[p] = '\0';
        char val[32];
        snprintf(val, sizeof(val), "%zu", i - 1);
        tui_modal_push(app, e->title[0] ? e->title : "entry", preview, val, "", false);
    }
    pthread_mutex_unlock(&app->state_lock);
    app->modal_sel = 0;
    app->modal_scroll = 0;
    app->dirty = true;
}


void
tui_modal_open_features(tui_app_t* app)
{
    tui_modal_close(app);
    tui_modal_fill_features(app, 0);
}

void
tui_toggle_feature_item(tui_app_t* app, const char* feat, int keep_sel)
{
    bool next_val = false;
    if (strcmp(feat, "web_search") == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->enable_web_search = !app->enable_web_search;
        next_val = app->enable_web_search;
        pthread_mutex_unlock(&app->state_lock);
        if (next_val) {
            if (strcmp(ai_web_search_get_mode(), "disabled") == 0) {
                ai_web_search_set_mode("live");
            }
        } else {
            ai_web_search_set_mode("disabled");
        }
    } else if (strcmp(feat, "hooks") == 0) {
        next_val = !coding_hooks_is_enabled();
        coding_hooks_set_enabled(next_val);
    } else if (strcmp(feat, "mcp_pool") == 0) {
        next_val = !coding_local_mcp_is_pool_enabled();
        coding_local_mcp_set_pool_enabled(next_val);
    } else if (strcmp(feat, "lsp") == 0) {
        next_val = !coding_lsp_is_enabled();
        coding_lsp_set_enabled(next_val);
    } else if (strcmp(feat, "auto_compact") == 0) {
        pthread_mutex_lock(&app->state_lock);
        next_val = (app->auto_compact_pct < 0);
        app->auto_compact_pct = next_val ? 80 : -1;
        pthread_mutex_unlock(&app->state_lock);
    } else if (strcmp(feat, "bell") == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->enable_bell = !app->enable_bell;
        next_val = app->enable_bell;
        pthread_mutex_unlock(&app->state_lock);
    } else if (strcmp(feat, "thinking") == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->enable_thinking = !app->enable_thinking;
        app->show_thinking = app->enable_thinking;
        next_val = app->enable_thinking;
        pthread_mutex_unlock(&app->state_lock);
    } else if (strcmp(feat, "subagents") == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->enable_subagents = !app->enable_subagents;
        next_val = app->enable_subagents;
        pthread_mutex_unlock(&app->state_lock);
    } else if (strcmp(feat, "memories") == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->enable_memories = !app->enable_memories;
        next_val = app->enable_memories;
        pthread_mutex_unlock(&app->state_lock);
        coding_context_set_memories_config(next_val, 0);
    } else if (strcmp(feat, "mouse_scroll") == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->mouse_scroll_enabled = !app->mouse_scroll_enabled;
        next_val = app->mouse_scroll_enabled;
        if (!next_val) {
            tui_sel_clear_locked(app);
        }
        pthread_mutex_unlock(&app->state_lock);
        tui_apply_mouse_scroll_seq(next_val);
        tui_modal_fill_features(app, keep_sel);
        return;
    } else {
        return;
    }
    char err[256] = {0};
    (void)pico_coding_config_set_feature(feat, next_val, false, NULL, err, sizeof(err));
    tui_modal_fill_features(app, keep_sel);
}

void
tui_modal_open_prompts(tui_app_t* app)
{
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);

    coding_prompt_meta_t items[64];
    size_t               cnt = coding_prompts_discover(ws_copy, items, 64);
    if (cnt == 0) {
        tui_add_system_msg(
            app, "No custom prompt templates found (add ~/.pico-agent/prompts/<name>.md or .pico-agent/prompts/<name>.md).");
        return;
    }
    tui_modal_close(app);
    app->modal_kind = MODAL_PROMPTS;
    app->modal_filterable = true;
    snprintf(app->modal_title, sizeof(app->modal_title), "Custom Prompts (Enter to insert /prompts:<name>)");
    for (size_t i = 0; i < cnt; i++) {
        char desc[200];
        snprintf(desc,
                 sizeof(desc),
                 "[%.16s] %.170s",
                 items[i].source,
                 items[i].description[0] ? items[i].description
                                         : (items[i].argument_hint[0] ? items[i].argument_hint : "prompt template"));
        tui_modal_push(app, items[i].name, desc, items[i].name, items[i].source, false);
    }
    app->dirty = true;
}


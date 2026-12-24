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
ci_contains(const char* hay, const char* needle)
{
    if (!needle || !needle[0]) {
        return true;
    }
    if (!hay || !hay[0]) {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char* p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

void
tui_modal_close(tui_app_t* app)
{
    app->modal_kind = MODAL_NONE;
    app->modal_title[0] = '\0';
    app->modal_filterable = false;
    app->modal_sel = 0;
    app->modal_scroll = 0;
    app->modal_count = 0;
    sb_clear(&app->modal_filter);
    app->dirty = true;
}

static void
tui_modal_push(tui_app_t* app, const char* label, const char* desc, const char* value, const char* extra, bool active)
{
    if (app->modal_count >= app->modal_cap) {
        size_t            ncap = (app->modal_cap == 0) ? 16 : app->modal_cap * 2;
        tui_modal_item_t* ni = (tui_modal_item_t*)realloc(app->modal_items, ncap * sizeof(tui_modal_item_t));
        if (!ni) {
            return;
        }
        app->modal_items = ni;
        app->modal_cap = ncap;
    }
    tui_modal_item_t* it = &app->modal_items[app->modal_count++];
    memset(it, 0, sizeof(*it));
    snprintf(it->label, sizeof(it->label), "%.159s", label ? label : "");
    snprintf(it->desc, sizeof(it->desc), "%.199s", desc ? desc : "");
    snprintf(it->value, sizeof(it->value), "%.255s", value ? value : "");
    snprintf(it->extra, sizeof(it->extra), "%.63s", extra ? extra : "");
    it->active = active;
}

int
tui_modal_filtered_indices(const tui_app_t* app, int* out_idx, int max_out)
{
    const char* f = (app->modal_filterable && app->modal_filter.data) ? app->modal_filter.data : "";
    int         cnt = 0;
    for (size_t i = 0; i < app->modal_count && cnt < max_out; i++) {
        const tui_modal_item_t* it = &app->modal_items[i];
        if (!f[0] || ci_contains(it->label, f) || ci_contains(it->desc, f) || ci_contains(it->value, f)) {
            out_idx[cnt++] = (int)i;
        }
    }
    return cnt;
}

void
tui_modal_open_models(tui_app_t* app)
{
    tui_modal_close(app);
    app->modal_kind = MODAL_MODEL;
    app->modal_filterable = true;
    snprintf(app->modal_title, sizeof(app->modal_title), "Select Model (providers)");

    ai_config_t* cfg = ai_config_acquire();
    if (cfg && cfg->provider_count > 0) {
        const char* cur_p = app->provider[0] ? app->provider : cfg->default_provider;
        const char* cur_m = app->model[0] ? app->model : cfg->default_model;
        for (int i = 0; i < cfg->provider_count; i++) {
            const ai_provider_t* p = &cfg->providers[i];
            const char*          drv = ai_provider_resolve_driver(p);
            for (int j = 0; j < p->model_count; j++) {
                const char* m = p->models[j];
                if (!m || !m[0]) {
                    continue;
                }
                char lbl[160];
                snprintf(lbl, sizeof(lbl), "%s/%s", p->id, m);
                bool active = (cur_p && strcmp(p->id, cur_p) == 0 && cur_m && strcmp(m, cur_m) == 0);
                tui_modal_push(app, lbl, drv, m, p->id, active);
                if (active) {
                    app->modal_sel = (int)app->modal_count - 1;
                }
            }
        }
    }
    if (cfg) {
        ai_config_release(cfg);
    }
    if (app->modal_count == 0) {
        tui_modal_close(app);
        tui_add_system_msg(app, "No AI providers/models configured.");
        return;
    }
    app->dirty = true;
}

static void
format_rel_age(int64_t ts, char* out, size_t cap)
{
    int64_t now = (int64_t)time(NULL);
    int64_t d = (ts > 0 && now >= ts) ? (now - ts) : 0;
    if (d < 60) {
        snprintf(out, cap, "%llds ago", (long long)d);
    } else if (d < 3600) {
        snprintf(out, cap, "%lldm ago", (long long)(d / 60));
    } else if (d < 86400) {
        snprintf(out, cap, "%lldh ago", (long long)(d / 3600));
    } else {
        snprintf(out, cap, "%lldd ago", (long long)(d / 86400));
    }
}

void
tui_modal_open_resume(tui_app_t* app)
{
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);

    pico_cli_session_meta_t items[24];
    int                     cnt = pico_cli_session_list(ws_copy, items, 24);
    if (cnt == 0) {
        tui_add_system_msg(app, "No saved sessions found.");
        return;
    }
    tui_modal_close(app);
    app->modal_kind = MODAL_RESUME;
    app->modal_filterable = true;
    snprintf(app->modal_title, sizeof(app->modal_title), "Resume Session");
    for (int i = 0; i < cnt; i++) {
        char age[32];
        char desc[200];
        format_rel_age(items[i].updated_at, age, sizeof(age));
        snprintf(desc,
                 sizeof(desc),
                 "%s · %d msgs · %d tok · %s",
                 age,
                 items[i].message_count,
                 items[i].total_tokens,
                 items[i].title[0] ? items[i].title : "(untitled)");
        bool active = (strcmp(items[i].id, app->session_id) == 0);
        tui_modal_push(app, items[i].id, desc, items[i].id, "", active);
    }
    app->dirty = true;
}

void
tui_modal_open_approvals(tui_app_t* app)
{
    tui_modal_close(app);
    app->modal_kind = MODAL_APPROVALS;
    app->modal_filterable = false;
    pico_config_requirements_t* reqs =
        (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
    bool has_reqs = (reqs && pico_coding_requirements_load(reqs, false, NULL, 0) == 0 && reqs->loaded);
    if (has_reqs) {
        snprintf(app->modal_title, sizeof(app->modal_title), "Approval & Sandbox (admin policy active)");
    } else {
        snprintf(app->modal_title, sizeof(app->modal_title), "Approval & Sandbox Preset");
    }
    free(reqs);
    tui_modal_push(app,
                   "PLAN (Read-only)",
                   "sandbox=read-only, approval=on-request",
                   "plan",
                   "",
                   app->sandbox == AI_SANDBOX_READ_ONLY);
    tui_modal_push(app,
                   "EDIT (Ask on write/shell)",
                   "sandbox=workspace-write, approval=on-request",
                   "edit",
                   "",
                   app->sandbox == AI_SANDBOX_WORKSPACE_WRITE && app->approval == AI_APPROVAL_ON_REQUEST);
    tui_modal_push(app,
                   "AUTO (Workspace full auto)",
                   "sandbox=workspace-write, approval=never",
                   "auto",
                   "",
                   app->sandbox == AI_SANDBOX_WORKSPACE_WRITE && app->approval == AI_APPROVAL_NEVER);
    tui_modal_push(app,
                   "FULL ACCESS (Unrestricted)",
                   "sandbox=danger-full-access, approval=never",
                   "danger",
                   "",
                   app->sandbox == AI_SANDBOX_DANGER_FULL_ACCESS);
    for (size_t i = 0; i < app->modal_count; i++) {
        if (app->modal_items[i].active) {
            app->modal_sel = (int)i;
            break;
        }
    }
    app->dirty = true;
}

void
tui_modal_open_effort(tui_app_t* app)
{
    tui_modal_close(app);
    app->modal_kind = MODAL_EFFORT;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Reasoning Effort");
    const char* cur = app->reasoning_effort[0] ? app->reasoning_effort : "auto";
    tui_modal_push(app, "auto", "Provider default reasoning effort", "auto", "", strcmp(cur, "auto") == 0);
    tui_modal_push(app, "minimal", "Minimal reasoning for lowest latency", "minimal", "", strcmp(cur, "minimal") == 0);
    tui_modal_push(app, "low", "Faster responses, lighter reasoning", "low", "", strcmp(cur, "low") == 0);
    tui_modal_push(app, "medium", "Balanced speed and reasoning depth", "medium", "", strcmp(cur, "medium") == 0);
    tui_modal_push(app, "high", "Deep reasoning for hard tasks", "high", "", strcmp(cur, "high") == 0);
    tui_modal_push(app, "xhigh", "Extra-high reasoning depth for toughest problems", "xhigh", "", strcmp(cur, "xhigh") == 0);
    for (size_t i = 0; i < app->modal_count; i++) {
        if (app->modal_items[i].active) {
            app->modal_sel = (int)i;
            break;
        }
    }
    app->dirty = true;
}

void
tui_modal_open_hist_search(tui_app_t* app)
{
    if (app->hist_count == 0) {
        tui_add_system_msg(app, "No history entries yet.");
        return;
    }
    tui_modal_close(app);
    app->modal_kind = MODAL_HIST_SEARCH;
    app->modal_filterable = true;
    snprintf(app->modal_title, sizeof(app->modal_title), "Search History (Ctrl+R)");
    for (int i = app->hist_count - 1; i >= 0; i--) {
        const char* entry = app->input_hist[i];
        if (!entry || !entry[0]) {
            continue;
        }
        bool dup = false;
        for (size_t j = 0; j < app->modal_count; j++) {
            if (strcmp(app->modal_items[j].value, entry) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        char one_line[160];
        size_t pos = 0;
        for (const char* p = entry; *p && pos + 1 < sizeof(one_line); p++) {
            one_line[pos++] = (*p == '\n' || *p == '\r') ? ' ' : *p;
        }
        one_line[pos] = '\0';
        tui_modal_push(app, one_line, "", entry, "", false);
    }
    app->dirty = true;
}

void
tui_modal_open_skills(tui_app_t* app)
{
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);

    coding_skill_meta_t items[64];
    size_t              cnt = coding_skills_discover(ws_copy, items, 64);
    if (cnt == 0) {
        tui_add_system_msg(app, "No local SKILL.md entries found (add .agents/skills/<name>/SKILL.md).");
        return;
    }
    tui_modal_close(app);
    app->modal_kind = MODAL_SKILLS;
    app->modal_filterable = true;
    snprintf(app->modal_title, sizeof(app->modal_title), "Local Skills (Enter to insert $skill)");
    for (size_t i = 0; i < cnt; i++) {
        char desc[200];
        snprintf(desc,
                 sizeof(desc),
                 "[%.24s] %.160s",
                 items[i].source,
                 items[i].description[0] ? items[i].description : "Local SKILL.md");
        tui_modal_push(app, items[i].name, desc, items[i].name, items[i].source, false);
    }
    app->dirty = true;
}

void
tui_modal_open_mcp(tui_app_t* app)
{
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);

    coding_local_mcp_server_info_t items[32];
    size_t                         cnt = coding_local_mcp_list_servers(ws_copy, items, 32);
    if (cnt == 0) {
        tui_add_system_msg(app, "No local MCP servers configured (use `pico-agent mcp add ...`).");
        return;
    }
    tui_modal_close(app);
    app->modal_kind = MODAL_MCP;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Local MCP Servers (Space/e toggle, Enter/t test)");
    for (size_t i = 0; i < cnt; i++) {
        char tool_preview[96] = {0};
        if (items[i].enabled) {
            char tnames[4][128];
            size_t tcnt = coding_local_mcp_list_server_tools(ws_copy, items[i].name, tnames, 4);
            if (tcnt > 0) {
                size_t pos = (size_t)snprintf(tool_preview, sizeof(tool_preview), " · tools:");
                for (size_t k = 0; k < tcnt && k < 3 && pos + 2 < sizeof(tool_preview); k++) {
                    pos += (size_t)snprintf(tool_preview + pos,
                                            sizeof(tool_preview) - pos,
                                            "%s%.20s",
                                            k == 0 ? " " : ",",
                                            tnames[k]);
                }
            }
        }
        char desc[200];
        snprintf(desc,
                 sizeof(desc),
                 "[%s] [%.12s] %.90s%.60s",
                 items[i].enabled ? "ON" : "OFF",
                 items[i].transport,
                 items[i].target,
                 tool_preview);
        tui_modal_push(app, items[i].name, desc, items[i].name, items[i].transport, items[i].enabled);
    }
    app->dirty = true;
}

void
tui_modal_open_personality(tui_app_t* app)
{
    char cur[24] = {0};
    pthread_mutex_lock(&app->state_lock);
    snprintf(cur, sizeof(cur), "%s", app->personality[0] ? app->personality : "pragmatic");
    pthread_mutex_unlock(&app->state_lock);
    tui_modal_close(app);
    app->modal_kind = MODAL_PERSONALITY;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Communication Personality (Enter to apply)");
    tui_modal_push(app,
                   "pragmatic",
                   "Direct, concise engineering focus (default)",
                   "pragmatic",
                   "",
                   strcmp(cur, "pragmatic") == 0);
    tui_modal_push(app,
                   "friendly",
                   "Warm, collaborative explanations alongside edits",
                   "friendly",
                   "",
                   strcmp(cur, "friendly") == 0);
    tui_modal_push(app,
                   "terse",
                   "Minimal prose, code-first findings & diffs",
                   "terse",
                   "",
                   strcmp(cur, "terse") == 0);
    app->dirty = true;
}


static void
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
    app->modal_count = 0;
    app->modal_kind = MODAL_THEME;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Select Theme (Enter apply, Esc close)");
    tui_modal_push(app, "codex", "Default cyan/green Codex styling", "codex", "", strcmp(app->theme, "codex") == 0);
    tui_modal_push(app, "nord", "Cool blue Nord palette", "nord", "", strcmp(app->theme, "nord") == 0);
    tui_modal_push(app, "mono", "Monochrome high-contrast (NO_COLOR friendly)", "mono", "", strcmp(app->theme, "mono") == 0);
    app->modal_sel = 0;
    app->modal_scroll = 0;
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

void
tui_modal_open_rewind(tui_app_t* app)
{
    if (tui_is_running(app)) {
        tui_add_system_msg(app, "Cannot /rewind while a task is running.");
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    size_t tc = app->undo_stack.turn_count;
    if (tc == 0) {
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, "No checkpoints available to rewind.");
        return;
    }
    tui_modal_close(app);
    app->modal_kind = MODAL_REWIND;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Rewind Checkpoints (Enter to restore)");
    for (size_t i = tc; i > 0; i--) {
        const pico_undo_turn_t* t = &app->undo_stack.turns[i - 1];
        char                    lbl[160];
        char                    desc[200];
        char                    val[32];
        snprintf(lbl,
                 sizeof(lbl),
                 "#%zu  %.120s",
                 i,
                 t->label[0] ? t->label : "(file edits)");
        const char* first_f = (t->count > 0 && t->files[0].rel_path) ? t->files[0].rel_path : "";
        snprintf(desc,
                 sizeof(desc),
                 "%zu file(s)%s%.120s",
                 t->count,
                 first_f[0] ? ": " : "",
                 first_f);
        snprintf(val, sizeof(val), "%zu", i - 1);
        tui_modal_push(app, lbl, desc, val, "", i == tc);
    }
    pthread_mutex_unlock(&app->state_lock);
    app->dirty = true;
}

void
tui_derive_exec_rule_prefix(const char* command, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!command || !command[0]) {
        return;
    }
    const char* p = command;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        const char* eq = p;
        while (*eq && (isalnum((unsigned char)*eq) || *eq == '_')) {
            eq++;
        }
        if (eq > p && *eq == '=') {
            p = eq + 1;
            while (*p && !isspace((unsigned char)*p)) {
                p++;
            }
            continue;
        }
        break;
    }
    const char* t1_s = p;
    while (*p && !isspace((unsigned char)*p) && *p != '|' && *p != '&' && *p != ';') {
        p++;
    }
    size_t t1_len = (size_t)(p - t1_s);
    if (t1_len == 0) {
        return;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    const char* t2_s = p;
    size_t      t2_len = 0;
    if (*p && *p != '-' && *p != '|' && *p != '&' && *p != ';' && *p != '\'' && *p != '"' &&
        *p != '/' && *p != '.') {
        while (*p && !isspace((unsigned char)*p) && *p != '|' && *p != '&' && *p != ';') {
            p++;
        }
        t2_len = (size_t)(p - t2_s);
    }
    if (t2_len > 0 && t1_len + 1 + t2_len < cap) {
        snprintf(out, cap, "%.*s %.*s", (int)t1_len, t1_s, (int)t2_len, t2_s);
    } else {
        snprintf(out, cap, "%.*s", (int)(t1_len < cap - 1 ? t1_len : cap - 1), t1_s);
    }
}

void
tui_reload_exec_policy_from_disk(tui_app_t* app)
{
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);
    pico_coding_config_t cfg;
    pico_coding_config_load(ws_copy, NULL, &cfg);
    coding_exec_policy_set_rules(cfg.exec_rules, cfg.exec_rule_count);
}

void
tui_modal_apply_selected(tui_app_t* app)
{
    int idx_map[256];
    int fcnt = tui_modal_filtered_indices(app, idx_map, 256);
    if (fcnt == 0) {
        tui_modal_close(app);
        return;
    }
    if (app->modal_sel >= fcnt) {
        app->modal_sel = 0;
    }
    tui_modal_item_t sel = app->modal_items[idx_map[app->modal_sel]];
    tui_modal_kind_t kind = app->modal_kind;
    tui_modal_close(app);

    if (kind == MODAL_MODEL) {
        char msg[256];
        pthread_mutex_lock(&app->state_lock);
        if (sel.extra[0]) {
            snprintf(app->provider, sizeof(app->provider), "%s", sel.extra);
        }
        snprintf(app->model, sizeof(app->model), "%.127s", sel.value);
        snprintf(msg, sizeof(msg), "Switched model to: %s/%s", app->provider, app->model);
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
    } else if (kind == MODAL_RESUME) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /resume while a task is running.");
            return;
        }
        pico_cli_session_meta_t loaded;
        csilk_json_t*           lhist = NULL;
        if (pico_cli_session_load(sel.value, &loaded, &lhist) == 0 && lhist) {
            pthread_mutex_lock(&app->state_lock);
            csilk_json_free(app->history);
            app->history = lhist;
            snprintf(app->session_id, sizeof(app->session_id), "%s", loaded.id);
            if (loaded.model[0]) {
                snprintf(app->model, sizeof(app->model), "%s", loaded.model);
            }
            if (loaded.provider[0]) {
                snprintf(app->provider, sizeof(app->provider), "%s", loaded.provider);
            }
            if (loaded.reasoning_effort[0]) {
                snprintf(app->reasoning_effort, sizeof(app->reasoning_effort), "%s", loaded.reasoning_effort);
            }
            app->session_total_tokens = loaded.total_tokens;
            app->compact_count = loaded.compact_count;
            app->last_prompt_tokens = loaded.last_prompt_tokens;
            app->active_plan_json[0] = '\0';
            app->turn_plan_active = false;
            app->has_running_subagents = false;
            app->turn_ignored_sa_count = 0;
            app->session_cost = loaded.total_cost;
            pico_undo_stack_clear(&app->undo_stack);
            tui_rebuild_transcript_from_history_locked(app);
            char msg[160];
            snprintf(msg,
                     sizeof(msg),
                     "Resumed session %s (%zu messages).",
                     app->session_id,
                     csilk_json_array_size(app->history));
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
            app->last_turn_failed = false;
            sb_clear(&app->last_failed_prompt);
            sb_clear(&app->last_failed_display_prompt);
            app->last_failed_image_count = 0;
            pthread_mutex_unlock(&app->state_lock);
        }
    } else if (kind == MODAL_APPROVALS) {
        ai_sandbox_mode_t    want_sb = AI_SANDBOX_WORKSPACE_WRITE;
        ai_approval_policy_t want_ap = AI_APPROVAL_ON_REQUEST;
        const char*          label = NULL;
        if (strcmp(sel.value, "plan") == 0) {
            want_sb = AI_SANDBOX_READ_ONLY;
            want_ap = AI_APPROVAL_ON_REQUEST;
            label = "Preset set to PLAN (read-only + on-request)";
        } else if (strcmp(sel.value, "edit") == 0) {
            want_sb = AI_SANDBOX_WORKSPACE_WRITE;
            want_ap = AI_APPROVAL_ON_REQUEST;
            label = "Preset set to EDIT (workspace-write + on-request)";
        } else if (strcmp(sel.value, "auto") == 0) {
            want_sb = AI_SANDBOX_WORKSPACE_WRITE;
            want_ap = AI_APPROVAL_NEVER;
            label = "Preset set to AUTO (workspace-write + never)";
        } else if (strcmp(sel.value, "danger") == 0) {
            want_sb = AI_SANDBOX_DANGER_FULL_ACCESS;
            want_ap = AI_APPROVAL_NEVER;
            label = "Preset set to FULL ACCESS (danger-full-access + never)";
        }
        if (label) {
            pico_config_requirements_t* reqs =
                (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
            bool blocked = false;
            char bmsg[256] = {0};
            if (reqs && pico_coding_requirements_load(reqs, false, NULL, 0) == 0 && reqs->loaded &&
                (!pico_coding_requirements_allows_sandbox(reqs, want_sb) ||
                 !pico_coding_requirements_allows_approval(reqs, want_ap))) {
                blocked = true;
                snprintf(bmsg,
                         sizeof(bmsg),
                         "Preset '%.24s' is disallowed by requirements (%.160s)",
                         sel.value,
                         reqs->source_path);
            }
            free(reqs);
            pthread_mutex_lock(&app->state_lock);
            if (blocked) {
                tui_add_entry_locked(app, ENTRY_ERROR, "Error", bmsg);
            } else {
                app->sandbox = want_sb;
                app->approval = want_ap;
                tui_add_entry_locked(app, ENTRY_SYSTEM, "", label);
            }
            app->scroll_offset = 0;
            pthread_mutex_unlock(&app->state_lock);
        }
    } else if (kind == MODAL_EFFORT) {
        char msg[96];
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(sel.value, "auto") == 0) {
            app->reasoning_effort[0] = '\0';
        } else {
            snprintf(app->reasoning_effort, sizeof(app->reasoning_effort), "%.15s", sel.value);
        }
        snprintf(msg, sizeof(msg), "Reasoning effort set to: %.63s", sel.value);
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
    } else if (kind == MODAL_HIST_SEARCH) {
        sb_clear(&app->input);
        sb_append(&app->input, sel.value);
        app->cursor = app->input.len;
        app->popup_dismissed = true;
        app->dirty = true;
    } else if (kind == MODAL_SKILLS) {
        char   ins[160];
        size_t ilen = (size_t)snprintf(ins, sizeof(ins), "$%.127s ", sel.value);
        sb_reserve(&app->input, ilen);
        if (app->input.len + ilen + 1 <= app->input.cap) {
            if (app->cursor > app->input.len) {
                app->cursor = app->input.len;
            }
            memmove(app->input.data + app->cursor + ilen,
                    app->input.data + app->cursor,
                    app->input.len - app->cursor + 1);
            memcpy(app->input.data + app->cursor, ins, ilen);
            app->input.len += ilen;
            app->cursor += ilen;
        }
        app->popup_dismissed = true;
        app->dirty = true;
    } else if (kind == MODAL_MCP) {
        char ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        size_t tcnt = 0;
        char   err[256] = {0};
        if (coding_local_mcp_test_server(ws_copy, sel.value, &tcnt, err, sizeof(err)) == 0) {
            char msg[256];
            snprintf(msg, sizeof(msg), "MCP '%.100s': OK (%zu tool(s) discovered)", sel.value, tcnt);
            tui_add_system_msg(app, msg);
        } else {
            char msg[384];
            snprintf(msg,
                     sizeof(msg),
                     "MCP '%.100s' error: %.240s",
                     sel.value,
                     err[0] ? err : "connection failed");
            tui_add_error_msg(app, msg);
        }
    } else if (kind == MODAL_PROMPTS) {
        char   ins[160];
        size_t ilen = (size_t)snprintf(ins, sizeof(ins), "/prompts:%.127s ", sel.value);
        sb_clear(&app->input);
        sb_append_n(&app->input, ins, ilen);
        app->cursor = app->input.len;
        app->popup_dismissed = true;
        app->dirty = true;
    } else if (kind == MODAL_PERSONALITY) {
        char err[256] = {0};
        pthread_mutex_lock(&app->state_lock);
        char msg[128];
        if (strcmp(sel.value, "friendly") == 0) {
            snprintf(app->personality, sizeof(app->personality), "friendly");
        } else if (strcmp(sel.value, "terse") == 0) {
            snprintf(app->personality, sizeof(app->personality), "terse");
        } else {
            snprintf(app->personality, sizeof(app->personality), "pragmatic");
        }
        pthread_mutex_unlock(&app->state_lock);
        coding_context_set_overrides(app->personality, NULL, NULL);
        (void)pico_coding_config_set_key("personality", app->personality, false, NULL, err, sizeof(err));
        snprintf(msg, sizeof(msg), "Personality set to '%s'.", app->personality);
        tui_add_system_msg(app, msg);
    } else if (kind == MODAL_FEATURES) {
        tui_toggle_feature_item(app, sel.value, app->modal_sel);
        return;
    } else if (kind == MODAL_THEME) {
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->theme, sizeof(app->theme), "%.15s", sel.value);
        pthread_mutex_unlock(&app->state_lock);
        char msg[96];
        snprintf(msg, sizeof(msg), "Theme set to '%.15s'.", sel.value);
        tui_add_system_msg(app, msg);
    } else if (kind == MODAL_STATUSLINE) {
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(sel.value, "git") == 0) {
            app->status_show_git = !app->status_show_git;
        } else if (strcmp(sel.value, "tokens") == 0) {
            app->status_show_tokens = !app->status_show_tokens;
        } else if (strcmp(sel.value, "effort") == 0) {
            app->status_show_effort = !app->status_show_effort;
        }
        pthread_mutex_unlock(&app->state_lock);
        tui_modal_open_statusline(app);
        return;
    } else if (kind == MODAL_FIND) {
        size_t idx = (size_t)strtoul(sel.value, NULL, 10);
        pthread_mutex_lock(&app->state_lock);
        if (idx < app->entry_count) {
            app->scroll_target_entry = (int)idx;
        }
        pthread_mutex_unlock(&app->state_lock);
        app->dirty = true;
    } else if (kind == MODAL_REWIND) {
        size_t target_count = (size_t)strtoul(sel.value, NULL, 10);
        char   summary[512] = {0};
        size_t hlen = 0;
        int    restored = 0;
        pthread_mutex_lock(&app->state_lock);
        hlen = app->history ? csilk_json_array_size(app->history) : 0;
        restored = pico_undo_rewind_to(
            &app->undo_stack, target_count, summary, sizeof(summary), &hlen);
        if (restored > 0 && app->history && hlen < csilk_json_array_size(app->history)) {
            csilk_json_t* next = csilk_json_array();
            for (size_t i = 0; i < hlen; i++) {
                csilk_json_t* it = csilk_json_array_get(app->history, i);
                if (it) {
                    csilk_json_array_append(next, csilk_json_copy(it));
                }
            }
            csilk_json_free(app->history);
            app->history = next;
        }
        tui_save_session_locked(app);
        char msg[768];
        snprintf(msg,
                 sizeof(msg),
                 "Rewound to checkpoint #%zu (restored %d file(s): %.480s).",
                 target_count + 1,
                 restored,
                 summary[0] ? summary : "none");
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        tui_refresh_git_summary(app);
    }
}

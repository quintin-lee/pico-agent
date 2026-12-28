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

void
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
                const char* pid = p->id[0] ? p->id : "";
                char        lbl[160];
                size_t      pid_len = strnlen(pid, 63);
                size_t      m_len = strnlen(m, 95);
                memcpy(lbl, pid, pid_len);
                lbl[pid_len] = '/';
                memcpy(lbl + pid_len + 1, m, m_len);
                lbl[pid_len + 1 + m_len] = '\0';
                bool active = (cur_p && strcmp(pid, cur_p) == 0 && cur_m && strcmp(m, cur_m) == 0);
                tui_modal_push(app, lbl, drv, m, pid, active);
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

    coding_skill_meta_t items[CODING_SKILL_DISCOVER_MAX];
    size_t              cnt = coding_skills_discover(ws_copy, items, CODING_SKILL_DISCOVER_MAX);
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



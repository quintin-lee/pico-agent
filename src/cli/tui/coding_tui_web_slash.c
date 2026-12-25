#include "cli/tui/coding_tui_priv.h"
#include "cli/config/coding_config.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/tools/web_search_tool.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char*
trim_dup(const char* s)
{
    if (!s) {
        return strdup("");
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
        len--;
    }
    char* out = (char*)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

static void
tui_show_search_status(tui_app_t* app)
{
    bool ws_on = false;
    pthread_mutex_lock(&app->state_lock);
    ws_on = app->enable_web_search;
    pthread_mutex_unlock(&app->state_lock);

    const char* mode = ai_web_search_get_mode();
    const char* searx = getenv("PICO_AGENT_SEARCH_URL");
    const char* brave = getenv("BRAVE_API_KEY");
    const char* fdir = getenv("PICO_AGENT_FETCH_DIRECT");

    sbuf_t b = {0};
    sb_printf(&b,
              "Web tools: %s (mode: %s)\n"
              "Search providers (fallback order):\n"
              "  1. SearXNG    [%s]\n"
              "  2. Brave API  [%s]\n"
              "  3. DuckDuckGo [enabled]\n"
              "  4. Bing       [enabled]\n"
              "  5. Wikipedia  [zh/en fallback]\n"
              "Fetch mode: %s",
              ws_on ? "ON" : "OFF",
              mode ? mode : "live",
              (searx && searx[0]) ? "configured" : "unset PICO_AGENT_SEARCH_URL",
              (brave && brave[0]) ? "configured" : "unset BRAVE_API_KEY",
              (fdir && strcmp(fdir, "1") == 0) ? "direct only (PICO_AGENT_FETCH_DIRECT=1)"
                                               : "Jina Reader for HTML, direct for raw/JSON/MD");
    tui_add_system_msg(app, b.data ? b.data : "");
    sb_free(&b);
}

static void
tui_show_tools_summary(tui_app_t* app)
{
    char ws_copy[PATH_MAX];
    bool ws_on = false;
    bool sa_on = true;
    bool mem_on = true;
    bool read_only = false;
    bool plan_mode = false;
    char sa_auto[16] = {0};
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    ws_on = app->enable_web_search;
    sa_on = app->enable_subagents;
    mem_on = app->enable_memories;
    read_only = (app->sandbox == AI_SANDBOX_READ_ONLY);
    plan_mode = app->plan_mode;
    snprintf(sa_auto, sizeof(sa_auto), "%s", app->subagent_auto_mode[0] ? app->subagent_auto_mode : "auto");
    pthread_mutex_unlock(&app->state_lock);

    coding_skill_meta_t            tmp_sk;
    size_t                         sk_cnt = coding_skills_discover(ws_copy, &tmp_sk, 1);
    coding_local_mcp_server_info_t mcps[32];
    size_t                         mcp_cnt = coding_local_mcp_list_servers(ws_copy, mcps, 32);
    size_t                         mcp_enabled = 0;
    for (size_t i = 0; i < mcp_cnt; i++) {
        if (mcps[i].enabled) {
            mcp_enabled++;
        }
    }
    const char* mode = ai_web_search_get_mode();

    sbuf_t b = {0};
    sb_append(&b, "Active tools:\n");
    sb_printf(&b,
              "  Coding:     ON (%s) — read_file, list_dir, search_files, find_files, file_outline, lsp_query, apply_patch, shell_exec, run_checks, shell_start/poll/stop, view_image, update_plan, request_user_input\n",
              (read_only || plan_mode) ? "read-only/plan" : "workspace");
    if (ws_on) {
        sb_printf(&b, "  Web:        ON (%s) — web_search, fetch_webpage\n", mode ? mode : "live");
    } else {
        sb_append(&b, "  Web:        OFF — web_search, fetch_webpage\n");
    }
    sb_printf(&b,
              "  Subagents:  %s%s%s%s — delegate_task, spawn_agent, send_to_agent, wait_agent, list_agents, close_agent\n",
              sa_on ? "ON" : "OFF",
              sa_on ? " (" : "",
              sa_on ? sa_auto : "",
              sa_on ? ")" : "");
    sb_printf(&b,
              "  Memories:   %s — save_memory, list_memories, forget_memory\n",
              mem_on ? "ON" : "OFF");
    sb_printf(&b,
              "  Skills:     %s — use_skill, list_skills\n",
              sk_cnt > 0 ? "ON (local skills found)" : "no local skills");
    sb_printf(&b,
              "  Local MCP:  %zu/%zu server(s) enabled (/mcp to manage)\n",
              mcp_enabled,
              mcp_cnt);
    sb_append(&b, "Tips: /search <query> | /fetch <url> [--raw] | /search on|off|live|cached|status|clear");
    tui_add_system_msg(app, b.data ? b.data : "");
    sb_free(&b);
}

bool
tui_handle_slash_web_and_tools(tui_app_t* app, const char* line)
{
    if (!app || !line) {
        return false;
    }
    if (strcmp(line, "/tools") == 0) {
        tui_show_tools_summary(app);
        return true;
    }
    if (strcmp(line, "/search") == 0 || strncmp(line, "/search ", 8) == 0) {
        char* arg = trim_dup(strncmp(line, "/search ", 8) == 0 ? line + 8 : "");
        if (!arg) {
            return true;
        }
        if (arg[0] == '\0') {
            pthread_mutex_lock(&app->state_lock);
            bool want_on = !app->enable_web_search;
            pthread_mutex_unlock(&app->state_lock);
            if (want_on) {
                pico_config_requirements_t* reqs =
                    (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
                if (reqs && pico_coding_requirements_load(reqs, false, NULL, 0) == 0 &&
                    reqs->loaded && !pico_coding_requirements_allows_web_search(reqs, "live")) {
                    char emsg[256];
                    snprintf(emsg,
                             sizeof(emsg),
                             "Web search mode 'live' is disallowed by requirements (%.160s)",
                             reqs->source_path);
                    free(reqs);
                    tui_add_error_msg(app, emsg);
                    free(arg);
                    return true;
                }
                free(reqs);
            }
            pthread_mutex_lock(&app->state_lock);
            app->enable_web_search = want_on;
            bool on = app->enable_web_search;
            pthread_mutex_unlock(&app->state_lock);
            ai_web_search_set_mode(on ? "live" : "disabled");
            tui_add_system_msg(app,
                               on ? "Web search: ON (live — web_search + fetch_webpage enabled)"
                                  : "Web search: OFF");
        } else if (strcmp(arg, "on") == 0) {
            const char* target_wm =
                (strcmp(ai_web_search_get_mode(), "disabled") == 0) ? "live" : ai_web_search_get_mode();
            pico_config_requirements_t* reqs =
                (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
            if (reqs && pico_coding_requirements_load(reqs, false, NULL, 0) == 0 &&
                reqs->loaded && !pico_coding_requirements_allows_web_search(reqs, target_wm)) {
                char emsg[256];
                snprintf(emsg,
                         sizeof(emsg),
                         "Web search mode '%s' is disallowed by requirements (%.160s)",
                         target_wm,
                         reqs->source_path);
                free(reqs);
                tui_add_error_msg(app, emsg);
                free(arg);
                return true;
            }
            free(reqs);
            pthread_mutex_lock(&app->state_lock);
            app->enable_web_search = true;
            pthread_mutex_unlock(&app->state_lock);
            if (strcmp(ai_web_search_get_mode(), "disabled") == 0) {
                ai_web_search_set_mode("live");
            }
            char msg[128];
            snprintf(msg,
                     sizeof(msg),
                     "Web search: ON (%s — web_search + fetch_webpage enabled)",
                     ai_web_search_get_mode());
            tui_add_system_msg(app, msg);
        } else if (strcmp(arg, "off") == 0 || strcmp(arg, "disabled") == 0) {
            pico_config_requirements_t* reqs =
                (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
            if (reqs && pico_coding_requirements_load(reqs, false, NULL, 0) == 0 &&
                reqs->loaded && !pico_coding_requirements_allows_web_search(reqs, "disabled")) {
                char emsg[256];
                snprintf(emsg,
                         sizeof(emsg),
                         "Web search mode 'disabled' is disallowed by requirements (%.160s)",
                         reqs->source_path);
                free(reqs);
                tui_add_error_msg(app, emsg);
                free(arg);
                return true;
            }
            free(reqs);
            pthread_mutex_lock(&app->state_lock);
            app->enable_web_search = false;
            pthread_mutex_unlock(&app->state_lock);
            ai_web_search_set_mode("disabled");
            tui_add_system_msg(app, "Web search: OFF");
        } else if (strcmp(arg, "live") == 0) {
            pico_config_requirements_t* reqs =
                (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
            if (reqs && pico_coding_requirements_load(reqs, false, NULL, 0) == 0 &&
                reqs->loaded && !pico_coding_requirements_allows_web_search(reqs, "live")) {
                char emsg[256];
                snprintf(emsg,
                         sizeof(emsg),
                         "Web search mode 'live' is disallowed by requirements (%.160s)",
                         reqs->source_path);
                free(reqs);
                tui_add_error_msg(app, emsg);
                free(arg);
                return true;
            }
            free(reqs);
            pthread_mutex_lock(&app->state_lock);
            app->enable_web_search = true;
            pthread_mutex_unlock(&app->state_lock);
            ai_web_search_set_mode("live");
            tui_add_system_msg(app, "Web search: ON (live — web_search + fetch_webpage enabled)");
        } else if (strcmp(arg, "cached") == 0) {
            pico_config_requirements_t* reqs =
                (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
            if (reqs && pico_coding_requirements_load(reqs, false, NULL, 0) == 0 &&
                reqs->loaded && !pico_coding_requirements_allows_web_search(reqs, "cached")) {
                char emsg[256];
                snprintf(emsg,
                         sizeof(emsg),
                         "Web search mode 'cached' is disallowed by requirements (%.160s)",
                         reqs->source_path);
                free(reqs);
                tui_add_error_msg(app, emsg);
                free(arg);
                return true;
            }
            free(reqs);
            pthread_mutex_lock(&app->state_lock);
            app->enable_web_search = true;
            pthread_mutex_unlock(&app->state_lock);
            ai_web_search_set_mode("cached");
            tui_add_system_msg(app, "Web search: ON (cached — web_search + fetch_webpage enabled)");
        } else if (strcmp(arg, "clear") == 0 || strcmp(arg, "clear-cache") == 0) {
            ai_web_search_clear_cache();
            tui_add_system_msg(app, "Web search cache cleared.");
        } else if (strcmp(arg, "status") == 0) {
            tui_show_search_status(app);
        } else {
            bool on = false;
            pthread_mutex_lock(&app->state_lock);
            on = app->enable_web_search;
            pthread_mutex_unlock(&app->state_lock);
            if (!on) {
                tui_add_system_msg(app, "Web search is OFF — run /search on (or /search live) first.");
            } else {
                tui_start_web_tool(app, "web_search", arg, false);
            }
        }
        free(arg);
        return true;
    }
    if (strcmp(line, "/fetch") == 0 || strncmp(line, "/fetch ", 7) == 0) {
        char* arg = trim_dup(strncmp(line, "/fetch ", 7) == 0 ? line + 7 : "");
        if (!arg || !arg[0]) {
            free(arg);
            tui_add_system_msg(app, "Usage: /fetch <http(s)://url> [--raw]");
            return true;
        }
        bool  raw_mode = false;
        char* url = arg;
        if (strncmp(url, "--raw ", 6) == 0) {
            raw_mode = true;
            url += 6;
            while (*url == ' ' || *url == '\t') {
                url++;
            }
        } else {
            size_t alen = strlen(url);
            if (alen >= 6 && strcmp(url + alen - 6, " --raw") == 0) {
                raw_mode = true;
                size_t end = alen - 6;
                while (end > 0 && (url[end - 1] == ' ' || url[end - 1] == '\t')) {
                    end--;
                }
                url[end] = '\0';
            }
        }
        if (!url[0]) {
            tui_add_system_msg(app, "Usage: /fetch <http(s)://url> [--raw]");
        } else {
            tui_start_web_tool(app, "fetch_webpage", url, raw_mode);
        }
        free(arg);
        return true;
    }
    return false;
}

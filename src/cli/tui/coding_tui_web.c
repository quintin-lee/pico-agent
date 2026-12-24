#include "cli/tui/coding_tui_priv.h"
#include "cli/config/coding_config.h"
#include "services/ai/ai_tools.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/tools/web_search_tool.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

const char*
tui_web_status_label(const tui_app_t* app, char* buf, size_t cap)
{
    if (!buf || cap == 0) {
        return "off";
    }
    if (!app || !app->enable_web_search) {
        snprintf(buf, cap, "off");
        return buf;
    }
    const char* mode = ai_web_search_get_mode();
    if (mode && strcmp(mode, "cached") == 0) {
        snprintf(buf, cap, "on (cached)");
    } else if (mode && strcmp(mode, "disabled") == 0) {
        snprintf(buf, cap, "off (mode=disabled)");
    } else {
        snprintf(buf, cap, "on (live)");
    }
    return buf;
}

static void
append_single_line_clipped(sbuf_t* out, const char* src, size_t max_chars)
{
    if (!out || !src || !src[0]) {
        return;
    }
    sbuf_t clean = {0};
    tui_sanitize_plain(src, strlen(src), &clean, true);
    const char* s = clean.data ? clean.data : "";
    bool        in_sp = true;
    size_t      chars = 0;
    size_t      pos = 0;
    while (pos < clean.len && chars < max_chars) {
        unsigned char c = (unsigned char)s[pos];
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!in_sp) {
                sb_append_n(out, " ", 1);
                chars++;
                in_sp = true;
            }
            pos++;
            continue;
        }
        size_t next = utf8_next_char(s, clean.len, pos, NULL);
        if (next <= pos) {
            break;
        }
        sb_append_n(out, s + pos, next - pos);
        chars++;
        in_sp = false;
        pos = next;
    }
    while (out->len > 0 && out->data && out->data[out->len - 1] == ' ') {
        out->len--;
        out->data[out->len] = '\0';
    }
    if (pos < clean.len) {
        sb_append(out, "...");
    }
    sb_free(&clean);
}

void
tui_format_web_tool_output(const char* name, const char* result_json, sbuf_t* out)
{
    if (!out || !result_json || !result_json[0]) {
        return;
    }
    csilk_json_t* obj = csilk_json_parse(result_json);
    if (!obj || !csilk_json_is_object(obj)) {
        csilk_json_free(obj);
        sb_append(out, result_json);
        return;
    }
    const char* err = csilk_json_get_string(obj, "error");
    if (err && err[0]) {
        const char* msg = csilk_json_get_string(obj, "message");
        if (!msg || !msg[0]) {
            msg = csilk_json_get_string(obj, "reason");
        }
        if (msg && msg[0]) {
            sb_printf(out, "error: %s — %s", err, msg);
        } else {
            sb_printf(out, "error: %s", err);
        }
        csilk_json_free(obj);
        return;
    }

    if (name && strcmp(name, "web_search") == 0) {
        const csilk_json_t* arr = csilk_json_get_array(obj, "results");
        size_t              n = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
        if (n == 0) {
            sb_append(out, "(no results)");
            csilk_json_free(obj);
            return;
        }
        if (n > 10) {
            n = 10;
        }
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* it = csilk_json_array_get(arr, i);
            const char*         title = it ? csilk_json_get_string(it, "title") : NULL;
            const char*         url = it ? csilk_json_get_string(it, "url") : NULL;
            const char*         snip = it ? csilk_json_get_string(it, "snippet") : NULL;
            if (i > 0) {
                sb_append(out, "\n");
            }
            sb_printf(out, "%zu. ", i + 1);
            append_single_line_clipped(out, (title && title[0]) ? title : "(untitled)", 120);
            if (url && url[0]) {
                sb_append(out, "\n   ");
                append_single_line_clipped(out, url, 160);
            }
            if (snip && snip[0]) {
                sb_append(out, "\n   ");
                append_single_line_clipped(out, snip, 180);
            }
        }
    } else if (name && strcmp(name, "fetch_webpage") == 0) {
        const char* title = csilk_json_get_string(obj, "title");
        const char* url = csilk_json_get_string(obj, "url");
        const char* ct = csilk_json_get_string(obj, "content_type");
        const char* content = csilk_json_get_string(obj, "content");
        if (title && title[0]) {
            sb_append(out, "Title: ");
            append_single_line_clipped(out, title, 140);
            sb_append(out, "\n");
        }
        if (url && url[0]) {
            sb_append(out, "URL: ");
            append_single_line_clipped(out, url, 160);
            sb_append(out, "\n");
        }
        if (ct && ct[0]) {
            sb_printf(out, "Type: %s\n", ct);
        }
        if (content && content[0]) {
            sb_append(out, "\n");
            size_t clen = strlen(content);
            size_t limit = 4000;
            if (clen > limit) {
                char* tmp = (char*)malloc(limit + 1);
                if (tmp) {
                    memcpy(tmp, content, limit);
                    tmp[limit] = '\0';
                    mf_utf8_truncate(tmp, limit);
                    sb_append(out, tmp);
                    free(tmp);
                } else {
                    sb_append_n(out, content, limit);
                }
                sb_append(out, "\n... (truncated)");
            } else {
                sb_append(out, content);
            }
        }
    }
    csilk_json_free(obj);
}

static void*
tui_web_tool_worker(void* arg)
{
    tui_app_t* app = (tui_app_t*)arg;
    char       tool_name[32] = {0};
    char*      arg_copy = NULL;
    bool       raw_mode = false;
    size_t     entry_idx = 0;

    pthread_mutex_lock(&app->state_lock);
    snprintf(tool_name, sizeof(tool_name), "%s", app->active_web_tool);
    arg_copy = strdup(app->active_web_arg.data ? app->active_web_arg.data : "");
    raw_mode = app->active_web_raw;
    entry_idx = app->active_web_entry_idx;
    pthread_mutex_unlock(&app->state_lock);

    csilk_json_t* args = csilk_json_object();
    if (strcmp(tool_name, "web_search") == 0) {
        csilk_json_add_string(args, "query", arg_copy ? arg_copy : "");
        csilk_json_add_number(args, "num_results", 5.0);
    } else {
        csilk_json_add_string(args, "url", arg_copy ? arg_copy : "");
        if (raw_mode) {
            csilk_json_add_bool(args, "raw", true);
        }
    }

    char* result_json = ai_tools_execute_parsed_cancel(
        NULL, 1, 0, args, tool_name, &app->turn_cancel, NULL);
    csilk_json_free(args);
    free(arg_copy);

    char   summary[384] = {0};
    bool   is_err = false;
    sbuf_t preview = {0};
    if (result_json && result_json[0]) {
        pico_cli_format_tool_result(tool_name, result_json, summary, sizeof(summary), &is_err);
        tui_format_web_tool_output(tool_name, result_json, &preview);
    } else {
        is_err = true;
        snprintf(summary, sizeof(summary), "empty tool result");
    }
    free(result_json);

    pthread_mutex_lock(&app->state_lock);
    if (entry_idx < app->entry_count) {
        tui_entry_t* e = &app->entries[entry_idx];
        if (e->kind == ENTRY_TOOL && strcmp(e->title, tool_name) == 0) {
            e->done = true;
            e->is_err = is_err;
            e->always_preview = true;
            if (e->started_ms > 0) {
                e->elapsed_ms = tui_monotonic_ms() - e->started_ms;
                if (e->elapsed_ms < 0) {
                    e->elapsed_ms = 0;
                }
            }
            sb_clear(&e->text);
            sb_append(&e->text, summary);
            sb_clear(&e->output);
            if (preview.data && preview.len > 0) {
                sb_append_n(&e->output, preview.data, preview.len);
            }
        }
    }
    app->turn_running = false;
    app->web_mode = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);

    sb_free(&preview);
    tui_wake(app);
    return NULL;
}

void
tui_start_web_tool(tui_app_t* app, const char* tool_name, const char* arg_text, bool raw_mode)
{
    if (!app || !tool_name || !tool_name[0] || !arg_text || !arg_text[0]) {
        return;
    }
    tui_join_previous_worker(app);
    pthread_mutex_lock(&app->state_lock);
    if (app->turn_running) {
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Wait for current task to finish or press Ctrl+C.");
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    snprintf(app->active_web_tool, sizeof(app->active_web_tool), "%s", tool_name);
    sb_clear(&app->active_web_arg);
    sb_append(&app->active_web_arg, arg_text);
    app->active_web_raw = raw_mode;

    size_t idx = tui_add_entry_locked(app, ENTRY_TOOL, tool_name, "");
    if (strcmp(tool_name, "web_search") == 0) {
        snprintf(app->entries[idx].args, sizeof(app->entries[idx].args), "\"%.480s\"", arg_text);
    } else {
        snprintf(app->entries[idx].args,
                 sizeof(app->entries[idx].args),
                 "%.480s%s",
                 arg_text,
                 raw_mode ? " (raw)" : "");
    }
    app->entries[idx].done = false;
    app->entries[idx].always_preview = true;
    app->entries[idx].started_ms = tui_monotonic_ms();
    app->entries[idx].elapsed_ms = -1;
    app->active_web_entry_idx = idx;
    app->scroll_offset = 0;
    app->turn_cancel = false;
    app->turn_running = true;
    app->shell_mode = false;
    app->compact_mode = false;
    app->web_mode = true;
    app->turn_start_sec = time(NULL);
    app->turn_started_ms = tui_monotonic_ms();
    snprintf(app->active_status_text,
             sizeof(app->active_status_text),
             "Running %s: %.80s",
             tool_name,
             arg_text);
    tui_utf8_trim_incomplete_tail(app->active_status_text);
    if (pthread_create(&app->turn_thread, NULL, tui_web_tool_worker, app) == 0) {
        app->turn_thread_valid = true;
    } else {
        app->turn_running = false;
        app->web_mode = false;
        app->entries[idx].done = true;
        app->entries[idx].is_err = true;
        sb_append(&app->entries[idx].text, "failed to spawn web tool thread");
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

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
    char              ws_copy[PATH_MAX];
    bool              ws_on = false;
    bool              sa_on = true;
    bool              mem_on = true;
    bool              read_only = false;
    bool              plan_mode = false;
    char              sa_auto[16] = {0};
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    ws_on = app->enable_web_search;
    sa_on = app->enable_subagents;
    mem_on = app->enable_memories;
    read_only = (app->sandbox == AI_SANDBOX_READ_ONLY);
    plan_mode = app->plan_mode;
    snprintf(sa_auto, sizeof(sa_auto), "%s", app->subagent_auto_mode[0] ? app->subagent_auto_mode : "auto");
    pthread_mutex_unlock(&app->state_lock);

    coding_skill_meta_t tmp_sk;
    size_t              sk_cnt = coding_skills_discover(ws_copy, &tmp_sk, 1);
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

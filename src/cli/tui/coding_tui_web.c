#include "cli/tui/coding_tui_priv.h"
#include "services/ai/ai_tools.h"
#include "services/ai/tools/web_search_tool.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    if (idx == SIZE_MAX) {
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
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

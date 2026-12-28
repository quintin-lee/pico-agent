#include "cli/tui/coding_tui_priv.h"

#include "common/db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static tui_entry_t*
tui_find_tool_entry_locked(tui_app_t* app, const char* call_id, const char* name)
{
    if (call_id && call_id[0]) {
        for (size_t i = app->entry_count; i > 0; i--) {
            tui_entry_t* e = &app->entries[i - 1];
            if (e->kind == ENTRY_TOOL && strcmp(e->tool_id, call_id) == 0) {
                return e;
            }
        }
    }
    if (name && name[0]) {
        for (size_t i = app->entry_count; i > 0; i--) {
            tui_entry_t* e = &app->entries[i - 1];
            if (e->kind == ENTRY_TOOL && !e->done && strcmp(e->title, name) == 0) {
                return e;
            }
        }
    }
    for (size_t i = app->entry_count; i > 0; i--) {
        tui_entry_t* e = &app->entries[i - 1];
        if (e->kind == ENTRY_TOOL && !e->done) {
            return e;
        }
    }
    return NULL;
}

void
tui_on_text_chunk(const char* chunk, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    if (!chunk || !chunk[0]) {
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    if (!app->has_active_asst || app->active_asst_idx >= app->entry_count ||
        app->entries[app->active_asst_idx].kind != ENTRY_ASSISTANT) {
        const char* p = chunk;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
        }
        if (*p == '\0') {
            pthread_mutex_unlock(&app->state_lock);
            return;
        }
        /* Trim leading blank lines while preserving indent on the first non-blank line */
        const char* line_start = chunk;
        for (const char* q = chunk; q < p; q++) {
            if (*q == '\r' || *q == '\n') {
                line_start = q + 1;
            }
        }
        chunk = line_start;
        if (app->active_asst_acc.len > 0) {
            sb_append(&app->active_asst_acc, "\n\n");
        }
        app->active_asst_idx = tui_add_entry_locked(app, ENTRY_ASSISTANT, "Agent", "");
        app->has_active_asst = true;
    }
    sb_append(&app->active_asst_acc, chunk);
    sb_append(&app->entries[app->active_asst_idx].text, chunk);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void
tui_on_thinking_chunk(const char* chunk, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    if (!chunk || !chunk[0]) {
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    if (!app->has_active_think || app->active_think_idx >= app->entry_count ||
        app->entries[app->active_think_idx].kind != ENTRY_THINKING) {
        app->active_think_idx = tui_add_entry_locked(app, ENTRY_THINKING, "Thinking", "");
        app->has_active_think = true;
    }
    sb_append(&app->entries[app->active_think_idx].text, chunk);
    /* Live status line: show a tail fragment only while thinking is visible
     * (Ctrl+T on); otherwise keep the static label so hidden thinking never
     * leaks into the status bar. */
    if (app->show_thinking) {
        const char* data = app->entries[app->active_think_idx].text.data;
        size_t      dlen = app->entries[app->active_think_idx].text.len;
        const char* frag = "";
        char        cut[48];
        if (data && dlen > 0) {
            /* Use the final non-empty line of the thinking text (bounded
             * scan of the last 128 bytes, UTF-8 boundary aligned). */
            size_t lo = dlen > 128 ? dlen - 128 : 0;
            while (lo < dlen && ((unsigned char)data[lo] & 0xC0) == 0x80) {
                lo++;
            }
            const char* nl = data + dlen;
            while (nl > data + lo) {
                nl--;
                if (*nl == '\n') {
                    bool empty = true;
                    for (const char* q = nl + 1; q < data + dlen; q++) {
                        if (*q != ' ' && *q != '\t' && *q != '\r') {
                            empty = false;
                            break;
                        }
                    }
                    if (!empty) {
                        nl++;
                        break;
                    }
                }
            }
            if (nl >= data + dlen) {
                nl = data + lo;
            }
            while (*nl == ' ' || *nl == '\t') {
                nl++;
            }
            const char* lim = data + dlen;
            size_t off = 0, w = 0;
            while (nl + off < lim) {
                int    cw = 0;
                size_t nx = utf8_next_char(nl, (size_t)(lim - nl), off, &cw);
                if (nx <= off) {
                    break;
                }
                if (w > 0 && w + cw > 32) {
                    break;
                }
                w += cw;
                off = nx;
            }
            memcpy(cut, nl, off);
            cut[off] = '\0';
            tui_utf8_trim_incomplete_tail(cut);
            frag = cut[0] ? cut : "";
        }
        snprintf(app->active_status_text, sizeof(app->active_status_text),
                 "Thinking: %s", frag[0] ? frag : "…");
    } else {
        /* Thinking is toggled off (Ctrl+T): static label only, no content. */
        snprintf(app->active_status_text, sizeof(app->active_status_text), "Thinking");
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void
tui_on_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    char       summary[512] = {0};
    pico_cli_format_tool_call(name, args_json, summary, sizeof(summary));

    if (name && strcmp(name, "apply_patch") == 0 && args_json && args_json[0]) {
        pthread_mutex_lock(&app->state_lock);
        pico_undo_snapshot_apply_patch_args(&app->undo_stack, app->workspace_root, args_json);
        pthread_mutex_unlock(&app->state_lock);
    }

    pthread_mutex_lock(&app->state_lock);
    app->has_active_asst = false;
    app->has_active_think = false;
    const char* display_name = (name && name[0]) ? name : "tool";
    char        vbuf[96];
    const char* verb = pico_cli_tool_display_verb(display_name, vbuf, sizeof(vbuf));
    size_t      idx = tui_add_entry_locked(app, ENTRY_TOOL, display_name, "");
    snprintf(app->entries[idx].tool_id, sizeof(app->entries[idx].tool_id), "%s", id ? id : "");
    snprintf(app->entries[idx].args, sizeof(app->entries[idx].args), "%s", summary);
    app->entries[idx].done = false;
    app->entries[idx].started_ms = tui_monotonic_ms();
    app->entries[idx].elapsed_ms = -1;
    snprintf(app->active_status_text,
             sizeof(app->active_status_text),
             "Running %s%s%s",
             verb,
             summary[0] ? ": " : "",
             summary);
    tui_utf8_trim_incomplete_tail(app->active_status_text);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void
tui_on_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    char       summary[384] = {0};
    bool       is_err = false;
    pico_cli_format_tool_result(name, result_json, summary, sizeof(summary), &is_err);

    pthread_mutex_lock(&app->state_lock);
    if (name && strcmp(name, "apply_patch") == 0 && !is_err) {
        app->turn_had_patch_success = true;
    }
    tui_entry_t* e = tui_find_tool_entry_locked(app, id, name);
    if (e) {
        e->done = true;
        e->is_err = is_err;
        if (e->started_ms > 0) {
            e->elapsed_ms = tui_monotonic_ms() - e->started_ms;
            if (e->elapsed_ms < 0) {
                e->elapsed_ms = 0;
            }
        }
        sb_clear(&e->text);
        sb_append(&e->text, summary);
        if (name && (strcmp(name, "web_search") == 0 || strcmp(name, "fetch_webpage") == 0) &&
            result_json && result_json[0]) {
            sb_clear(&e->output);
            tui_format_web_tool_output(name, result_json, &e->output);
        } else if (name && strcmp(name, "run_checks") == 0 && result_json && result_json[0]) {
            sb_clear(&e->output);
            tui_format_run_checks_output(result_json, &e->output);
            if (e->output.len > 0) {
                e->always_preview = true;
            }
        } else if (is_err && e->output.len == 0 && result_json && result_json[0]) {
            csilk_json_t* rj = csilk_json_parse(result_json);
            if (rj && csilk_json_is_object(rj)) {
                const char* err_out = csilk_json_get_string(rj, "stderr");
                if (!err_out || !err_out[0]) {
                    err_out = csilk_json_get_string(rj, "stdout");
                }
                if (!err_out || !err_out[0]) {
                    err_out = csilk_json_get_string(rj, "output");
                }
                if (err_out && err_out[0]) {
                    size_t elen = strlen(err_out);
                    if (elen > TUI_TOOL_OUT_LIMIT) {
                        elen = TUI_TOOL_OUT_LIMIT;
                    }
                    sb_append_n(&e->output, err_out, elen);
                }
            }
            csilk_json_free(rj);
        }
        /* Shell-family tools: keep stdout visible as a head/tail preview and
         * tag the entry so the renderer can color the exit badge inline. */
        if (name && (strcmp(name, "shell_exec") == 0 || strcmp(name, "shell_command") == 0 ||
                     strcmp(name, "exec_command") == 0) &&
            result_json && result_json[0]) {
            csilk_json_t* rj = csilk_json_parse(result_json);
            if (rj && csilk_json_is_object(rj)) {
                const char* sb_backend = csilk_json_get_string(rj, "sandbox_backend");
                e->shell_ok = !is_err && (db_get_int(rj, "exit_code") == 0);
                if (e->output.len == 0) {
                    const char* out_str = csilk_json_get_string(rj, "stdout");
                    if (out_str && out_str[0]) {
                        size_t ol = strlen(out_str);
                        if (ol > TUI_TOOL_OUT_LIMIT) {
                            ol = TUI_TOOL_OUT_LIMIT;
                        }
                        sb_append_n(&e->output, out_str, ol);
                    }
                }
                if (sb_backend && sb_backend[0] && e->text.len > 0) {
                    sb_append(&e->text, " ");
                    sb_append(&e->text, sb_backend);
                }
            }
            csilk_json_free(rj);
        }
        snprintf(app->active_status_text, sizeof(app->active_status_text), "Working");
        app->dirty = true;
    }
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void
tui_on_tool_output_chunk(const char* call_id, const char* stream, const char* chunk, void* udata)
{
    (void)stream;
    tui_app_t* app = (tui_app_t*)udata;
    if (!chunk || !chunk[0]) {
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    tui_entry_t* e = tui_find_tool_entry_locked(app, call_id, NULL);
    if (e) {
        if (e->output.len < TUI_TOOL_OUT_LIMIT) {
            size_t rem = TUI_TOOL_OUT_LIMIT - e->output.len;
            size_t clen = strlen(chunk);
            sb_append_n(&e->output, chunk, clen < rem ? clen : rem);
        }
        app->dirty = true;
    }
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void
tui_on_file_diff(const char* call_id, const char* path, const char* diff_text, void* udata)
{
    (void)call_id;
    tui_app_t* app = (tui_app_t*)udata;
    if (!diff_text || !diff_text[0]) {
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    tui_add_entry_locked(app, ENTRY_DIFF, (path && path[0]) ? path : "Diff", diff_text);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void
tui_on_plan_update(const char* call_id, const char* plan_json, void* udata)
{
    (void)call_id;
    tui_app_t* app = (tui_app_t*)udata;
    if (!plan_json || !plan_json[0]) {
        return;
    }
    char          summary[160] = {0};
    csilk_json_t* parsed = csilk_json_parse(plan_json);
    if (parsed && csilk_json_is_object(parsed)) {
        const csilk_json_t* arr = csilk_json_get_array(parsed, "plan");
        size_t              total = arr ? csilk_json_array_size(arr) : 0;
        size_t              done = 0;
        const char*         active = NULL;
        for (size_t i = 0; i < total; i++) {
            const csilk_json_t* it = csilk_json_array_get(arr, i);
            const char*         st = it ? csilk_json_get_string(it, "status") : NULL;
            const char*         step = it ? csilk_json_get_string(it, "step") : NULL;
            if (st && strcmp(st, "completed") == 0) {
                done++;
            } else if (!active && st && strcmp(st, "in_progress") == 0 && step && step[0]) {
                active = step;
            }
        }
        if (total > 0) {
            if (active) {
                snprintf(summary, sizeof(summary), "Plan %zu/%zu · %s", done, total, active);
                tui_utf8_trim_incomplete_tail(summary);
            } else {
                snprintf(summary, sizeof(summary), "Plan %zu/%zu", done, total);
            }
        }
    }
    csilk_json_free(parsed);

    pthread_mutex_lock(&app->state_lock);
    if (plan_json && plan_json[0]) {
        snprintf(app->active_plan_json, sizeof(app->active_plan_json), "%s", plan_json);
        app->turn_plan_active = true;
    }
    if (summary[0]) {
        snprintf(app->active_plan_summary, sizeof(app->active_plan_summary), "%s", summary);
    }
    if (app->entry_count > 0 && app->entries[app->entry_count - 1].kind == ENTRY_PLAN) {
        tui_entry_t* pe = &app->entries[app->entry_count - 1];
        sb_clear(&pe->text);
        sb_append(&pe->text, plan_json);
    } else {
        tui_add_entry_locked(app, ENTRY_PLAN, "Plan", plan_json);
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void
tui_on_retry(int attempt, int max_retries, int delay_ms, const char* reason, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    char       smsg[256];
    snprintf(smsg,
             sizeof(smsg),
             "Retrying model call (%d/%d) in %.1fs: %.120s",
             attempt,
             max_retries,
             (double)delay_ms / 1000.0,
             (reason && reason[0]) ? reason : "transient error");
    pthread_mutex_lock(&app->state_lock);
    snprintf(app->active_status_text,
             sizeof(app->active_status_text),
             "Retrying (%d/%d)...",
             attempt,
             max_retries);
    tui_add_entry_locked(app, ENTRY_SYSTEM, "", smsg);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void
tui_on_segment(int                       segment_completed,
               int                       max_segments,
               int                       segment_iterations,
               int                       total_iterations,
               const ai_runtime_stats_t* stats,
               void*                     udata)
{
    (void)segment_iterations;
    (void)total_iterations;
    (void)stats;
    tui_app_t* app = (tui_app_t*)udata;
    if (!app) {
        return;
    }
    char smsg[128];
    snprintf(smsg,
             sizeof(smsg),
             "Segment %d/%d completed — continuing...",
             segment_completed,
             max_segments);
    pthread_mutex_lock(&app->state_lock);
    tui_add_entry_locked(app, ENTRY_SYSTEM, "", smsg);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void
tui_on_error(const ai_runtime_status_t* status, void* udata)
{
    tui_app_t*  app = (tui_app_t*)udata;
    const char* msg = (status && status->detail[0])
                          ? status->detail
                          : ((status && status->message[0]) ? status->message : "Execution error");
    pthread_mutex_lock(&app->state_lock);
    tui_add_entry_locked(app, ENTRY_ERROR, "Error", msg);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void
tui_on_compact(const char* trigger,
               const char* strategy,
               size_t      messages_compacted,
               size_t      tokens_before,
               size_t      tokens_after,
               const char* summary,
               void*       udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    pthread_mutex_lock(&app->state_lock);
    app->compact_count++;
    if (strategy && strcmp(strategy, "micro") == 0) {
        app->last_prompt_tokens =
            coding_compact_adjust_prompt_tokens(app->last_prompt_tokens, tokens_before, tokens_after);
    } else {
        app->last_prompt_tokens = 0;
    }
    tui_add_compact_entry_locked(
        app, trigger, strategy, messages_compacted, tokens_before, tokens_after, summary);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void
tui_on_done(const ai_runtime_stats_t* stats, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    pthread_mutex_lock(&app->state_lock);
    if (stats) {
        app->last_iterations = stats->iterations_done;
        app->last_tool_calls = stats->tool_calls_count;
        app->last_tokens = stats->total_tokens;
        app->last_elapsed_ms = stats->elapsed_ms;
        app->session_prompt_tokens += stats->prompt_tokens;
        if (stats->last_prompt_tokens > 0) {
            app->last_prompt_tokens = stats->last_prompt_tokens;
            app->last_cached_tokens = stats->last_cached_tokens;
        }
        app->session_cached_tokens += stats->cached_tokens;
        app->session_reasoning_tokens += stats->reasoning_tokens;
        app->session_completion_tokens += stats->completion_tokens;
        app->session_total_tokens += stats->total_tokens;
        app->session_tool_calls += stats->tool_calls_count;
        app->session_cost += stats->total_cost;
        app->turn_count++;
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void
tui_on_subagent_event(const char*                   event_type,
                      const coding_subagent_info_t* info,
                      const char*                   detail,
                      void*                         udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    if (!app || !event_type || !info) {
        return;
    }
    if (strcmp(event_type, "tool_call") == 0 || strcmp(event_type, "started") == 0 ||
        strcmp(event_type, "completed") == 0 || strcmp(event_type, "failed") == 0 ||
        strcmp(event_type, "cancelled") == 0 || strcmp(event_type, "steered") == 0) {
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(event_type, "started") == 0 || strcmp(event_type, "steered") == 0 ||
            strcmp(event_type, "tool_call") == 0) {
            app->has_running_subagents = true;
            for (size_t k = 0; k < app->turn_ignored_sa_count; k++) {
                if (strcmp(app->turn_ignored_sa_ids[k], info->agent_id) == 0) {
                    if (k + 1 < app->turn_ignored_sa_count) {
                        memmove(&app->turn_ignored_sa_ids[k],
                                &app->turn_ignored_sa_ids[k + 1],
                                (app->turn_ignored_sa_count - k - 1) * sizeof(app->turn_ignored_sa_ids[0]));
                    }
                    app->turn_ignored_sa_count--;
                    break;
                }
            }
        }
        if (strcmp(event_type, "tool_call") == 0) {
            snprintf(app->active_status_text,
                     sizeof(app->active_status_text),
                     "subagent %s/%s -> %s",
                     info->agent_id,
                     info->role,
                     detail && detail[0] ? detail : "tool");
        } else {
            snprintf(app->active_status_text,
                     sizeof(app->active_status_text),
                     "subagent %s/%s %s",
                     info->agent_id,
                     info->role,
                     event_type);
        }
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        tui_wake(app);
    }
}

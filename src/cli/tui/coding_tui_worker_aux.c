#include "cli/tui/coding_tui_priv.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
tui_shell_chunk_cb(const char* stream, const char* chunk, void* udata)
{
    (void)stream;
    tui_app_t* app = (tui_app_t*)udata;
    if (!chunk || !chunk[0]) {
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    if (app->active_shell_entry_idx < app->entry_count) {
        tui_entry_t* e = &app->entries[app->active_shell_entry_idx];
        if (e->output.len < TUI_TOOL_OUT_LIMIT) {
            size_t rem = TUI_TOOL_OUT_LIMIT - e->output.len;
            size_t clen = strlen(chunk);
            sb_append_n(&e->output, chunk, clen < rem ? clen : rem);
        }
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void*
tui_shell_worker(void* arg)
{
    tui_app_t* app = (tui_app_t*)arg;
    char       ws_copy[PATH_MAX];
    char*      cmd = NULL;
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    cmd = strdup(app->active_shell_cmd.data ? app->active_shell_cmd.data : "");
    pthread_mutex_unlock(&app->state_lock);

    coding_shell_result_t sres;
    coding_shell_run(ws_copy,
                     NULL,
                     cmd ? cmd : "",
                     AI_SANDBOX_DANGER_FULL_ACCESS,
                     true,
                     60000,
                     &app->turn_cancel,
                     tui_shell_chunk_cb,
                     app,
                     &sres);
    free(cmd);

    pthread_mutex_lock(&app->state_lock);
    if (app->active_shell_entry_idx < app->entry_count) {
        tui_entry_t* e = &app->entries[app->active_shell_entry_idx];
        e->done = true;
        e->is_err = (sres.exit_code != 0 || sres.timed_out || sres.cancelled);
        e->shell_ok = !e->is_err; /* reuse the inline exit badge + stdout preview */
        if (e->started_ms > 0) {
            e->elapsed_ms = tui_monotonic_ms() - e->started_ms;
            if (e->elapsed_ms < 0) {
                e->elapsed_ms = 0;
            }
        }
        sb_clear(&e->text);
        sb_printf(&e->text,
                  "exit %d%s%s",
                  sres.exit_code,
                  sres.timed_out ? " (timed out)" : "",
                  sres.cancelled ? " (cancelled)" : "");
        /* Keep the final stdout tail when the live stream filled the output
         * buffer (streaming and final buffers can diverge on truncation). */
        if (sres.stdout_buf && sres.stdout_buf[0]) {
            size_t sl = strlen(sres.stdout_buf);
            if (sl > TUI_TOOL_OUT_LIMIT) {
                sl = TUI_TOOL_OUT_LIMIT;
            }
            sb_clear(&e->output);
            sb_append_n(&e->output, sres.stdout_buf, sl);
        }
    }
    app->turn_running = false;
    app->shell_mode = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);

    coding_shell_result_free(&sres);
    tui_refresh_git_summary(app);
    tui_wake(app);
    return NULL;
}

static void*
tui_compact_worker(void* arg)
{
    tui_app_t*    app = (tui_app_t*)arg;
    char          focus[512] = {0};
    char          prov[64] = {0};
    char          mod[128] = {0};
    char          ws[PATH_MAX] = {0};
    char          sid[64] = {0};
    char          plan_json[4096] = {0};
    char          touched[2048] = {0};
    int           cfg_cw = 0;
    int           last_pt = 0;
    csilk_json_t* hcopy = NULL;

    pthread_mutex_lock(&app->state_lock);
    snprintf(focus, sizeof(focus), "%s", app->compact_focus);
    snprintf(prov, sizeof(prov), "%s", app->provider);
    snprintf(mod, sizeof(mod), "%s", app->model);
    snprintf(ws, sizeof(ws), "%s", app->workspace_root);
    snprintf(sid, sizeof(sid), "%s", app->session_id);
    snprintf(plan_json, sizeof(plan_json), "%s", app->active_plan_json);
    pico_undo_format_touched_files(&app->undo_stack, touched, sizeof(touched));
    cfg_cw = app->context_window;
    last_pt = app->last_prompt_tokens;
    if (app->history) {
        hcopy = csilk_json_copy(app->history);
        if (!hcopy) {
            size_t hl = 0;
            char*  hs = csilk_json_serialize(app->history, &hl);
            if (hs) {
                hcopy = csilk_json_parse(hs);
                free(hs);
            }
        }
    }
    pthread_mutex_unlock(&app->state_lock);

    coding_compact_options_t copts;
    coding_compact_options_init(&copts);
    copts.trigger = CODING_COMPACT_TRIGGER_MANUAL;
    copts.focus = focus[0] ? focus : NULL;
    copts.provider = prov;
    copts.model = mod;
    copts.workspace_root = ws;
    copts.session_id = sid;
    copts.active_plan_json = plan_json;
    copts.modified_files_summary = touched;
    copts.context_window = cfg_cw;
    copts.keep_min_messages = 4;
    copts.allow_llm = true;
    copts.run_hooks = true;
    copts.cancel_token = &app->turn_cancel;

    coding_compact_result_t cres;
    memset(&cres, 0, sizeof(cres));
    int rc = hcopy ? coding_compact_history(&hcopy, &copts, &cres) : -1;

    pthread_mutex_lock(&app->state_lock);
    bool cancelled = app->turn_cancel;
    if (cancelled) {
        csilk_json_free(hcopy);
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Compaction cancelled.");
    } else if (rc == 0 && cres.compacted && hcopy) {
        csilk_json_free(app->history);
        app->history = hcopy;
        app->compact_count++;
        app->last_prompt_tokens = 0;
        app->has_active_asst = false;
        app->has_active_think = false;
        tui_save_session_locked(app);
        tui_add_compact_entry_locked(app,
                                     cres.trigger_name,
                                     cres.strategy_name,
                                     cres.messages_compacted,
                                     cres.tokens_before,
                                     cres.tokens_after,
                                     cres.summary);
        app->scroll_offset = 0;
    } else if (cres.blocked_by_hook) {
        csilk_json_free(hcopy);
        char bmsg[320];
        snprintf(bmsg, sizeof(bmsg), "Compaction blocked by PreCompact hook: %s", cres.block_reason);
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", bmsg);
    } else if (rc == 0) {
        csilk_json_free(hcopy);
        char nmsg[160];
        snprintf(nmsg,
                 sizeof(nmsg),
                 "Nothing to compact yet (%zu messages, ~%zu est. tokens).",
                 cres.messages_before,
                 coding_compact_effective_context_tokens(cres.tokens_before, last_pt));
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", nmsg);
    } else {
        csilk_json_free(hcopy);
        tui_add_entry_locked(app, ENTRY_ERROR, "Error", "Compaction failed.");
    }
    coding_compact_result_free(&cres);
    app->turn_running = false;
    app->compact_mode = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
    return NULL;
}

void
tui_start_shell(tui_app_t* app, const char* cmd)
{
    tui_join_previous_worker(app);
    pthread_mutex_lock(&app->state_lock);
    if (app->turn_running) {
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Wait for current task to finish or press Ctrl+C.");
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    sb_clear(&app->active_shell_cmd);
    sb_append(&app->active_shell_cmd, cmd);
    size_t idx = tui_add_entry_locked(app, ENTRY_TOOL, "!shell", "");
    if (idx == SIZE_MAX) {
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    snprintf(app->entries[idx].args, sizeof(app->entries[idx].args), "$ %s", cmd);
    app->entries[idx].done = false;
    app->entries[idx].started_ms = tui_monotonic_ms();
    app->entries[idx].elapsed_ms = -1;
    app->active_shell_entry_idx = idx;
    app->scroll_offset = 0;
    app->turn_cancel = false;
    app->turn_running = true;
    app->shell_mode = true;
    app->web_mode = false;
    app->turn_start_sec = time(NULL);
    snprintf(app->active_status_text, sizeof(app->active_status_text), "Running shell: %.60s", cmd);
    if (pthread_create(&app->turn_thread, NULL, tui_shell_worker, app) == 0) {
        app->turn_thread_valid = true;
    } else {
        app->turn_running = false;
        app->shell_mode = false;
        app->entries[idx].done = true;
        app->entries[idx].is_err = true;
        sb_append(&app->entries[idx].text, "failed to spawn shell thread");
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

void
tui_start_compact(tui_app_t* app, const char* focus)
{
    if (tui_is_running(app)) {
        tui_add_system_msg(app, "Cannot /compact while a task is running.");
        return;
    }
    tui_join_previous_worker(app);
    pthread_mutex_lock(&app->state_lock);
    if (app->turn_running) {
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, "Cannot /compact while a task is running.");
        return;
    }
    snprintf(app->compact_focus, sizeof(app->compact_focus), "%s", focus ? focus : "");
    app->turn_cancel = false;
    app->turn_running = true;
    app->shell_mode = false;
    app->web_mode = false;
    app->compact_mode = true;
    app->turn_start_sec = time(NULL);
    app->turn_started_ms = tui_monotonic_ms();
    snprintf(app->active_status_text, sizeof(app->active_status_text), "Compacting context");
    if (pthread_create(&app->turn_thread, NULL, tui_compact_worker, app) == 0) {
        app->turn_thread_valid = true;
    } else {
        app->turn_running = false;
        app->compact_mode = false;
        tui_add_entry_locked(app, ENTRY_ERROR, "Error", "Failed to spawn compact worker thread");
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

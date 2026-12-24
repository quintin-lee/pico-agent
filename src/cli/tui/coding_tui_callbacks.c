#include "cli/tui/coding_tui_priv.h"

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
    snprintf(app->active_status_text, sizeof(app->active_status_text), "Thinking");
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
    size_t idx = tui_add_entry_locked(app, ENTRY_TOOL, display_name, "");
    snprintf(app->entries[idx].tool_id, sizeof(app->entries[idx].tool_id), "%s", id ? id : "");
    snprintf(app->entries[idx].args, sizeof(app->entries[idx].args), "%s", summary);
    app->entries[idx].done = false;
    app->entries[idx].started_ms = tui_monotonic_ms();
    app->entries[idx].elapsed_ms = -1;
    snprintf(app->active_status_text,
             sizeof(app->active_status_text),
             "Running %s%s%s",
             display_name,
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

int
tui_on_approval_request(const ai_approval_request_t* req,
                        ai_approval_decision_t*      out_decision,
                        char*                        out_feedback,
                        size_t                       feedback_cap,
                        void*                        udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    if (!req || !out_decision) {
        return -1;
    }

    pthread_mutex_lock(&app->state_lock);
    app->approval_pending = true;
    app->approval_resolved = false;
    app->approval_req = *req;
    app->approval_decision = AI_APPROVAL_DENY;
    app->approval_feedback[0] = '\0';
    app->approval_btn_idx = 0;
    app->approval_feedback_mode = false;
    sb_clear(&app->feedback_input);
    bool ring_bell = app->enable_bell;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    if (ring_bell) {
        ssize_t ignored_b = write(STDOUT_FILENO, "\x07", 1);
        (void)ignored_b;
    }
    tui_wake(app);

    *out_decision = AI_APPROVAL_DENY;
    pthread_mutex_lock(&app->state_lock);
    for (;;) {
        if (app->approval_resolved) {
            *out_decision = app->approval_decision;
            if (out_feedback && feedback_cap > 0) {
                snprintf(out_feedback, feedback_cap, "%s", app->approval_feedback);
            }
            break;
        }
        if (app->turn_cancel || app->quit_requested || g_fatal_sig) {
            *out_decision = AI_APPROVAL_DENY;
            if (out_feedback && feedback_cap > 0) {
                snprintf(out_feedback, feedback_cap, "Cancelled by user");
            }
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&app->approval_cond, &app->state_lock, &ts);
    }
    app->approval_pending = false;
    app->approval_resolved = false;
    app->approval_feedback_mode = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
    return 0;
}

int
tui_on_user_input_request(const char* call_id,
                          const char* questions_json,
                          char*       out_answers_json,
                          size_t      answers_cap,
                          void*       udata)
{
    (void)call_id;
    tui_app_t* app = (tui_app_t*)udata;
    if (!app || !questions_json || !questions_json[0] || !out_answers_json || answers_cap == 0) {
        return -1;
    }
    csilk_json_t* root = csilk_json_parse(questions_json);
    const csilk_json_t* qarr = root ? csilk_json_get_array(root, "questions") : NULL;
    if (!qarr || !csilk_json_is_array(qarr) || csilk_json_array_size(qarr) == 0) {
        csilk_json_free(root);
        return -1;
    }

    pthread_mutex_lock(&app->state_lock);
    memset(app->ui_questions, 0, sizeof(app->ui_questions));
    memset(app->ui_answers, 0, sizeof(app->ui_answers));
    size_t n = csilk_json_array_size(qarr);
    if (n > 3) {
        n = 3;
    }
    app->ui_q_count = (int)n;
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* q = csilk_json_array_get(qarr, i);
        tui_ui_question_t*  dst = &app->ui_questions[i];
        const char* id = q ? csilk_json_get_string(q, "id") : NULL;
        const char* hdr = q ? csilk_json_get_string(q, "header") : NULL;
        const char* txt = q ? csilk_json_get_string(q, "question") : NULL;
        snprintf(dst->id, sizeof(dst->id), "%s", (id && id[0]) ? id : "q");
        if (!id || !id[0]) {
            snprintf(dst->id, sizeof(dst->id), "q%zu", i + 1);
        }
        snprintf(dst->header, sizeof(dst->header), "%s", (hdr && hdr[0]) ? hdr : dst->id);
        snprintf(dst->question, sizeof(dst->question), "%s", txt ? txt : "");
        const csilk_json_t* opts = q ? csilk_json_get_array(q, "options") : NULL;
        if (opts && csilk_json_is_array(opts)) {
            size_t on = csilk_json_array_size(opts);
            for (size_t oi = 0; oi < on && oi < 6; oi++) {
                const csilk_json_t* o = csilk_json_array_get(opts, oi);
                const char* lb = o ? csilk_json_get_string(o, "label") : NULL;
                const char* ds = o ? csilk_json_get_string(o, "description") : NULL;
                if (lb && lb[0]) {
                    snprintf(dst->opt_labels[dst->opt_count], sizeof(dst->opt_labels[0]), "%s", lb);
                    snprintf(dst->opt_descs[dst->opt_count], sizeof(dst->opt_descs[0]), "%s", ds ? ds : "");
                    dst->opt_count++;
                }
            }
        }
    }
    csilk_json_free(root);
    app->ui_q_idx = 0;
    app->ui_opt_sel = 0;
    app->ui_custom_mode = (app->ui_questions[0].opt_count == 0);
    sb_clear(&app->ui_custom_input);
    app->user_input_pending = true;
    app->user_input_resolved = false;
    app->user_input_cancelled = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);

    int rc = -1;
    pthread_mutex_lock(&app->state_lock);
    for (;;) {
        if (app->user_input_resolved) {
            if (!app->user_input_cancelled) {
                csilk_json_t* ans = csilk_json_object();
                for (int i = 0; i < app->ui_q_count; i++) {
                    csilk_json_add_string(ans, app->ui_questions[i].id, app->ui_answers[i]);
                }
                char* s = csilk_json_serialize(ans, NULL);
                csilk_json_free(ans);
                if (s) {
                    snprintf(out_answers_json, answers_cap, "%s", s);
                    free(s);
                    rc = 0;
                }
            }
            break;
        }
        if (app->turn_cancel || app->quit_requested || g_fatal_sig) {
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&app->user_input_cond, &app->state_lock, &ts);
    }
    app->user_input_pending = false;
    app->user_input_resolved = false;
    app->user_input_cancelled = false;
    app->ui_custom_mode = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
    return rc;
}

bool
tui_on_steer_poll(char* out_msg, size_t cap, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    if (!app || !out_msg || cap == 0) {
        return false;
    }
    bool got = false;
    pthread_mutex_lock(&app->state_lock);
    if (app->steer_prompt.len > 0 && app->steer_prompt.data) {
        snprintf(out_msg, cap, "%s", app->steer_prompt.data);
        sb_clear(&app->steer_prompt);
        tui_add_entry_locked(app, ENTRY_USER, "You [steer]", out_msg);
        app->scroll_offset = 0;
        app->dirty = true;
        got = true;
    }
    pthread_mutex_unlock(&app->state_lock);
    if (got) {
        tui_wake(app);
    }
    return got;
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

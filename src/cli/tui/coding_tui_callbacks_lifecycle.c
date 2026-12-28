/**
 * @file coding_tui_callbacks_lifecycle.c
 * @brief Turn-lifecycle runtime callbacks for the TUI (retry / segment /
 *        error / compact / done / subagent events). Split out of
 *        coding_tui_callbacks.c (streaming + tool callbacks stay there) to
 *        keep both translation units under the file-size threshold.
 */
#include "cli/tui/coding_tui_priv.h"

#include <stdio.h>
#include <string.h>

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
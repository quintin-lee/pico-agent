#include "cli/tui/coding_tui_priv.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void
tui_wake(tui_app_t* app)
{
    if (app->wake_pipe[1] >= 0) {
        char    b = 'u';
        ssize_t r = write(app->wake_pipe[1], &b, 1);
        (void)r;
    }
}

size_t
tui_add_entry_locked(tui_app_t* app, entry_kind_t kind, const char* title, const char* text)
{
    if (app->entry_count >= TUI_MAX_ENTRIES) {
        sb_free(&app->entries[0].text);
        sb_free(&app->entries[0].output);
        memmove(&app->entries[0],
                &app->entries[1],
                (app->entry_count - 1) * sizeof(tui_entry_t));
        app->entry_count--;
        if (app->has_active_asst && app->active_asst_idx > 0) {
            app->active_asst_idx--;
        } else {
            app->has_active_asst = false;
        }
        if (app->has_active_think && app->active_think_idx > 0) {
            app->active_think_idx--;
        } else {
            app->has_active_think = false;
        }
        if (app->active_shell_entry_idx > 0) {
            app->active_shell_entry_idx--;
        }
        if (app->active_web_entry_idx > 0) {
            app->active_web_entry_idx--;
        }
    }
    if (app->entry_count >= app->entry_cap) {
        size_t       ncap = (app->entry_cap == 0) ? 32 : app->entry_cap * 2;
        tui_entry_t* ne = (tui_entry_t*)realloc(app->entries, ncap * sizeof(tui_entry_t));
        if (!ne) {
            /* Explicit failure sentinel: callers that index entries[] with the
             * return value check SIZE_MAX (the old fallback could alias a real
             * entry index and corrupt an unrelated row). */
            return SIZE_MAX;
        }
        app->entries = ne;
        app->entry_cap = ncap;
    }
    size_t idx = app->entry_count++;
    memset(&app->entries[idx], 0, sizeof(tui_entry_t));
    app->entries[idx].kind = kind;
    if (title && title[0]) {
        snprintf(app->entries[idx].title, sizeof(app->entries[idx].title), "%s", title);
    }
    if (text && text[0]) {
        sb_append(&app->entries[idx].text, text);
    }
    app->dirty = true;
    return idx;
}

void
tui_add_system_msg(tui_app_t* app, const char* text)
{
    pthread_mutex_lock(&app->state_lock);
    tui_add_entry_locked(app, ENTRY_SYSTEM, "", text);
    app->scroll_offset = 0;
    pthread_mutex_unlock(&app->state_lock);
}

void
tui_add_error_msg(tui_app_t* app, const char* text)
{
    pthread_mutex_lock(&app->state_lock);
    tui_add_entry_locked(app, ENTRY_ERROR, "Error", text);
    app->scroll_offset = 0;
    pthread_mutex_unlock(&app->state_lock);
}

void
tui_refresh_git_summary(tui_app_t* app)
{
    char branch[128] = {0};
    int  dirty = 0;
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);

    pico_cli_git_summary(ws_copy, branch, sizeof(branch), &dirty);

    pthread_mutex_lock(&app->state_lock);
    snprintf(app->git_branch, sizeof(app->git_branch), "%s", branch);
    app->git_dirty_count = dirty;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
}

void
tui_save_session_locked(tui_app_t* app)
{
    if (app->ephemeral || !app->history || csilk_json_array_size(app->history) == 0) {
        return;
    }
    pico_cli_session_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    snprintf(meta.id, sizeof(meta.id), "%s", app->session_id);
    if (app->session_title[0]) {
        snprintf(meta.title, sizeof(meta.title), "%s", app->session_title);
    }
    snprintf(meta.workspace_root, sizeof(meta.workspace_root), "%s", app->workspace_root);
    snprintf(meta.provider, sizeof(meta.provider), "%s", app->provider);
    snprintf(meta.model, sizeof(meta.model), "%s", app->model);
    snprintf(meta.reasoning_effort, sizeof(meta.reasoning_effort), "%s", app->reasoning_effort);
    meta.sandbox = app->sandbox;
    meta.approval = app->approval;
    meta.updated_at = (int64_t)time(NULL);
    meta.total_tokens = app->session_total_tokens;
    meta.prompt_tokens = app->session_prompt_tokens;
    meta.completion_tokens = app->session_completion_tokens;
    meta.cached_tokens = app->session_cached_tokens;
    meta.reasoning_tokens = app->session_reasoning_tokens;
    meta.compact_count = app->compact_count;
    meta.last_prompt_tokens = app->last_prompt_tokens;
    meta.total_cost = app->session_cost;
    if (app->is_worktree) {
        snprintf(meta.worktree_base_repo, sizeof(meta.worktree_base_repo), "%s", app->worktree_base_repo);
        snprintf(meta.worktree_name, sizeof(meta.worktree_name), "%s", app->worktree_name);
    }
    pico_cli_session_save(&meta, app->history);
}

void
tui_add_compact_entry_locked(tui_app_t*  app,
                             const char* trigger,
                             const char* strategy,
                             size_t      msgs_compacted,
                             size_t      tok_before,
                             size_t      tok_after,
                             const char* summary)
{
    char   title[128];
    size_t saved_pct = (tok_before > tok_after && tok_before > 0)
                           ? (((tok_before - tok_after) * 100) / tok_before)
                           : 0;
    if (saved_pct > 100) {
        saved_pct = 100;
    }
    if (strategy && strcmp(strategy, "micro") == 0) {
        snprintf(title,
                 sizeof(title),
                 "Context micro-compacted (%.16s · %zu tool outputs · ~%zu -> ~%zu tok)",
                 (trigger && trigger[0]) ? trigger : "mid_turn",
                 msgs_compacted,
                 tok_before,
                 tok_after);
    } else {
        snprintf(title,
                 sizeof(title),
                 "Context compacted (%.16s · %.16s · %zu msgs · ~%zu -> ~%zu tok)",
                 (trigger && trigger[0]) ? trigger : "manual",
                 (strategy && strategy[0]) ? strategy : "heuristic",
                 msgs_compacted,
                 tok_before,
                 tok_after);
    }
    if (saved_pct > 0) {
        size_t tlen = strlen(title);
        if (tlen > 0 && title[tlen - 1] == ')' && tlen + 12 < sizeof(title)) {
            snprintf(title + tlen - 1, sizeof(title) - (tlen - 1), ", -%u%%)", (unsigned)saved_pct);
        }
    }
    tui_add_entry_locked(app, ENTRY_COMPACT, title, summary ? summary : "");
}

void
tui_rebuild_transcript_from_history_locked(tui_app_t* app)
{
    for (size_t i = 0; i < app->entry_count; i++) {
        sb_free(&app->entries[i].text);
        sb_free(&app->entries[i].output);
    }
    app->entry_count = 0;
    app->has_active_asst = false;
    app->has_active_think = false;
    app->scroll_offset = 0;

    if (!app->history || !csilk_json_is_array(app->history)) {
        return;
    }
    size_t n = csilk_json_array_size(app->history);
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* m = csilk_json_array_get(app->history, i);
        const char*   role = m ? csilk_json_get_string(m, "role") : NULL;
        const char*   content = m ? csilk_json_get_string(m, "content") : NULL;
        if (!role || !content) {
            continue;
        }
        csilk_json_t* cmeta = csilk_json_get_object(m, "pico_compact");
        if (cmeta) {
            const char* trig = csilk_json_get_string(cmeta, "trigger");
            const char* strat = csilk_json_get_string(cmeta, "strategy");
            csilk_json_t* mc_v = csilk_json_get(cmeta, "compacted_messages");
            csilk_json_t* tb_v = csilk_json_get(cmeta, "tokens_before");
            csilk_json_t* ta_v = csilk_json_get(cmeta, "tokens_after");
            size_t mc = (mc_v && csilk_json_is_number(mc_v)) ? (size_t)csilk_json_number_value(mc_v) : 0;
            size_t tb = (tb_v && csilk_json_is_number(tb_v)) ? (size_t)csilk_json_number_value(tb_v) : 0;
            size_t ta = (ta_v && csilk_json_is_number(ta_v)) ? (size_t)csilk_json_number_value(ta_v) : 0;
            tui_add_compact_entry_locked(app, trig, strat, mc, tb, ta, content);
        } else if (strcmp(role, "user") == 0) {
            tui_add_entry_locked(app, ENTRY_USER, "You", content);
        } else if (strcmp(role, "assistant") == 0) {
            tui_add_entry_locked(app, ENTRY_ASSISTANT, "Agent", content);
        } else {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", content);
        }
    }
}

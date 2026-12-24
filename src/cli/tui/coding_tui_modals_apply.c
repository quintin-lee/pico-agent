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
        const char* canonical = tui_theme_normalize(sel.value);
        if (!canonical) {
            canonical = "codex";
        }
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->theme, sizeof(app->theme), "%s", canonical);
        app->theme_before_modal[0] = '\0';
        pthread_mutex_unlock(&app->state_lock);
        char err[256] = {0};
        (void)pico_coding_config_set_key("tui_theme", canonical, false, NULL, err, sizeof(err));
        char msg[96];
        snprintf(msg, sizeof(msg), "Theme set to '%s'.", canonical);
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

#include "cli/tui/coding_tui_worker_priv.h"
#include "cli/session/coding_session_notify.h"
#include "services/ai/coding/context/coding_user_wrap.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void
coding_tui_worker_priv_run_pre_turn_compact(tui_app_t*    app,
                                            csilk_json_t* pre_hcopy,
                                            const char*   prov_copy,
                                            const char*   mod_copy,
                                            const char*   ws_copy,
                                            const char*   sid_copy_pre,
                                            const char*   plan_copy_pre,
                                            const char*   touched_copy_pre,
                                            int           cfg_cw,
                                            int           ac_pct)
{
    tui_wake(app);
    coding_compact_options_t copts;
    coding_compact_options_init(&copts);
    copts.trigger = CODING_COMPACT_TRIGGER_AUTO;
    copts.provider = prov_copy;
    copts.model = mod_copy;
    copts.workspace_root = ws_copy;
    copts.session_id = sid_copy_pre;
    copts.active_plan_json = plan_copy_pre;
    copts.modified_files_summary = touched_copy_pre;
    copts.context_window = cfg_cw;
    copts.auto_compact_pct = ac_pct;
    copts.keep_min_messages = 4;
    copts.allow_llm = true;
    copts.run_hooks = true;
    copts.cancel_token = &app->turn_cancel;

    coding_compact_result_t cres;
    if (coding_compact_history(&pre_hcopy, &copts, &cres) == 0 && cres.compacted) {
        pthread_mutex_lock(&app->state_lock);
        csilk_json_free(app->history);
        app->history = pre_hcopy;
        app->compact_count++;
        app->last_prompt_tokens = 0;
        tui_add_compact_entry_locked(app,
                                     cres.trigger_name,
                                     cres.strategy_name,
                                     cres.messages_compacted,
                                     cres.tokens_before,
                                     cres.tokens_after,
                                     cres.summary);
        tui_save_session_locked(app);
        snprintf(app->active_status_text, sizeof(app->active_status_text), "Working");
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        pre_hcopy = NULL;
    } else {
        pthread_mutex_lock(&app->state_lock);
        if (cres.blocked_by_hook) {
            char bmsg[320];
            snprintf(bmsg, sizeof(bmsg), "Auto-compact blocked by PreCompact hook: %s", cres.block_reason);
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", bmsg);
        }
        snprintf(app->active_status_text, sizeof(app->active_status_text), "Working");
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        csilk_json_free(pre_hcopy);
        pre_hcopy = NULL;
    }
    coding_compact_result_free(&cres);
    tui_wake(app);
}

bool
coding_tui_worker_priv_expand_prompt(tui_app_t*  app,
                                     const char* ws_copy,
                                     const char* sid_copy_pre,
                                     const char* prov_copy,
                                     const char* mod_copy,
                                     char*       raw_prompt,
                                     char*       ss_hook_ctx,
                                     const char  img_copies[AI_VISION_MAX_IMAGES][PATH_MAX],
                                     size_t      img_cnt,
                                     char**      out_expanded,
                                     char**      out_prompt_for_retry)
{
    char  ups_block[512] = {0};
    char* prompt_hook_ctx = NULL;
    if (!coding_hooks_run_user_prompt_submit(ws_copy,
                                             sid_copy_pre,
                                             raw_prompt ? raw_prompt : "",
                                             &prompt_hook_ctx,
                                             ups_block,
                                             sizeof(ups_block))) {
        char emsg[640];
        snprintf(emsg,
                 sizeof(emsg),
                 "Prompt blocked by UserPromptSubmit hook: %s",
                 ups_block[0] ? ups_block : "blocked");
        free(raw_prompt);
        free(ss_hook_ctx);
        free(prompt_hook_ctx);
        pthread_mutex_lock(&app->state_lock);
        tui_add_entry_locked(app, ENTRY_ERROR, "", emsg);
        app->turn_running = false;
        app->shell_mode = false;
        app->approval_pending = false;
        app->has_active_asst = false;
        app->has_active_think = false;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        tui_wake(app);
        return false;
    }

    char  attached[512] = {0};
    char* prompt_for_retry = strdup(raw_prompt ? raw_prompt : "");
    char* expanded = pico_cli_expand_at_mentions(ws_copy, raw_prompt ? raw_prompt : "", attached, sizeof(attached));
    free(raw_prompt);
    if ((ss_hook_ctx && ss_hook_ctx[0]) || (prompt_hook_ctx && prompt_hook_ctx[0])) {
        sbuf_t sb = {0};
        sb_append(&sb, expanded ? expanded : "");
        if (ss_hook_ctx && ss_hook_ctx[0]) {
            sb_append(&sb, "\n\n[SESSION HOOK CONTEXT]\n");
            sb_append(&sb, ss_hook_ctx);
        }
        if (prompt_hook_ctx && prompt_hook_ctx[0]) {
            sb_append(&sb, "\n\n[PROMPT HOOK CONTEXT]\n");
            sb_append(&sb, prompt_hook_ctx);
        }
        if (sb.data) {
            free(expanded);
            expanded = sb.data;
        }
    }
    free(ss_hook_ctx);
    free(prompt_hook_ctx);
    char  sk_attached[256] = {0};
    char* expanded2 = coding_skills_expand_dollar_mentions(
        ws_copy, expanded ? expanded : "", sk_attached, sizeof(sk_attached));
    if (expanded2) {
        free(expanded);
        expanded = expanded2;
    }
    /* user-wrap.md template wrapping: applies to the REAL user prompt only,
     * after hook/@mention/skill expansion so the template sees final content
     * (JeikCode UserWrapHook: last real user message only). */
    {
        char* wrapped = coding_user_wrap_apply(ws_copy, expanded ? expanded : "");
        if (wrapped) {
            free(expanded);
            expanded = wrapped;
        }
    }
    if (img_cnt > 0) {
        const char* img_ptrs[AI_VISION_MAX_IMAGES];
        for (size_t ii = 0; ii < img_cnt; ii++) {
            img_ptrs[ii] = img_copies[ii];
        }
        char* img_analysis = NULL;
        char  verr[256] = {0};
        if (coding_image_analyze_files(img_ptrs,
                                       img_cnt,
                                       "Describe these image(s) carefully for a software engineering task.",
                                       prov_copy,
                                       mod_copy,
                                       &img_analysis,
                                       verr,
                                       sizeof(verr)) == 0 &&
            img_analysis && img_analysis[0]) {
            size_t need = strlen(img_analysis) + (expanded ? strlen(expanded) : 0) + 64;
            char*  with_img = (char*)malloc(need);
            if (with_img) {
                snprintf(with_img,
                         need,
                         "[ATTACHED IMAGES ANALYSIS]\n%s\n\n%s",
                         img_analysis,
                         expanded ? expanded : "");
                free(expanded);
                expanded = with_img;
            }
            char imsg[128];
            snprintf(imsg, sizeof(imsg), "Analyzed %zu attached image(s).", img_cnt);
            tui_add_system_msg(app, imsg);
        } else {
            char imsg[320];
            snprintf(imsg, sizeof(imsg), "Image analysis failed: %s", verr[0] ? verr : "unknown error");
            tui_add_error_msg(app, imsg);
        }
        free(img_analysis);
    }
    if (attached[0]) {
        char info[640];
        snprintf(info, sizeof(info), "Attached context: %s", attached);
        tui_add_system_msg(app, info);
    }
    if (sk_attached[0]) {
        char info[320];
        snprintf(info, sizeof(info), "Invoked skill: %s", sk_attached);
        tui_add_system_msg(app, info);
    }
    *out_expanded = expanded;
    *out_prompt_for_retry = prompt_for_retry;
    return true;
}

void
 coding_tui_worker_priv_finalize_turn(tui_app_t*                 app,
                                     ai_runtime_context_t*      rctx,
                                     const ai_runtime_status_t* status,
                                     const char*                ws_copy,
                                     char*                      prompt_for_retry,
                                     const char                 img_copies[AI_VISION_MAX_IMAGES][PATH_MAX],
                                     const bool*                img_pasted,
                                     size_t                     img_cnt,
                                     size_t                     pre_turn_hist_len)
{
    pthread_mutex_lock(&app->state_lock);
    if (app->turn_had_patch_success) {
        pico_undo_mark_mutation(&app->undo_stack);
    }
    pico_undo_commit_turn(&app->undo_stack);
    app->turn_had_patch_success = false;
    if (app->restore_sandbox_after_turn) {
        app->sandbox = app->saved_sandbox_before_turn;
        app->restore_sandbox_after_turn = false;
    }
    if (rctx->compacted_history &&
        (status->code == AI_RUNTIME_ERR_OK ||
         (app->active_asst_acc.data && app->active_asst_acc.len > 0))) {
        csilk_json_free(app->history);
        app->history = rctx->compacted_history;
        rctx->compacted_history = NULL;
    }
    if (app->active_asst_acc.data && app->active_asst_acc.len > 0) {
        csilk_json_t* amsg = csilk_json_object();
        csilk_json_add_string(amsg, "role", "assistant");
        csilk_json_add_string(amsg, "content", app->active_asst_acc.data);
        csilk_json_array_append(app->history, amsg);
    } else if (status->code != AI_RUNTIME_ERR_OK) {
        tui_pop_trailing_user_locked(app);
    }
    tui_save_session_locked(app);
    bool was_cancelled = (status->code == AI_RUNTIME_ERR_CANCELLED || app->turn_cancel);
    if (status->code == AI_RUNTIME_ERR_OK) {
        app->last_turn_failed = false;
        sb_clear(&app->last_failed_prompt);
        sb_clear(&app->last_failed_display_prompt);
        app->last_failed_image_count = 0;
        if (strcmp(rctx->stats.finish_reason, "budget") == 0) {
            char bmsg[256];
            if (!app->task_limits.auto_continue) {
                snprintf(bmsg,
                         sizeof(bmsg),
                         "Turn limit reached (%d/%d). Send 'continue' to keep going, or adjust max_turns (--max-turns N / pico-agent config set max_turns N).",
                         rctx->stats.iterations_done,
                         rctx->limits.max_iterations);
            } else if (strcmp(rctx->stats.budget_reason, "max_segments") == 0) {
                snprintf(bmsg,
                         sizeof(bmsg),
                         "Segment limit reached (%d/%d segments). Send 'continue' to start a new turn with fresh budgets.",
                         rctx->stats.segments_used,
                         rctx->limits.max_segments);
            } else if (strcmp(rctx->stats.budget_reason, "timeout") == 0) {
                snprintf(bmsg, sizeof(bmsg), "Task timeout reached. Send 'continue' to start a new turn with refreshed budgets.");
            } else if (strcmp(rctx->stats.budget_reason, "token_budget") == 0) {
                snprintf(bmsg, sizeof(bmsg), "Task token budget reached. Send 'continue' to start a new turn with refreshed budgets.");
            } else if (strcmp(rctx->stats.budget_reason, "cost_budget") == 0) {
                snprintf(bmsg, sizeof(bmsg), "Task cost budget reached. Send 'continue' to start a new turn with refreshed budgets.");
            } else if (strcmp(rctx->stats.budget_reason, "tool_budget") == 0) {
                snprintf(bmsg, sizeof(bmsg), "Tool budget reached. Send 'continue' to start a new turn with refreshed budgets.");
            } else {
                snprintf(bmsg,
                         sizeof(bmsg),
                         "Segment limit reached (%d/%d segments). Send 'continue' to start a new turn with fresh budgets.",
                         rctx->stats.segments_used,
                         rctx->limits.max_segments);
            }
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", bmsg);
        } else if (app->plan_mode) {
            tui_add_entry_locked(app,
                                 ENTRY_SYSTEM,
                                 "",
                                 "Plan ready — press Shift+Tab or /mode edit to execute.");
        }
    } else if (!was_cancelled) {
        /* Turn failed: the attached images move to last_failed_* for /retry.
         * Pasted (session-temp) files stay on disk until shutdown or
         * /image clear; user files are never touched here. */
        app->last_turn_failed = true;
        sb_clear(&app->last_failed_prompt);
        if (prompt_for_retry && prompt_for_retry[0]) {
            sb_append(&app->last_failed_prompt, prompt_for_retry);
        }
        sb_clear(&app->last_failed_display_prompt);
        if (app->active_display_prompt.data && app->active_display_prompt.len > 0) {
            sb_append_n(&app->last_failed_display_prompt,
                        app->active_display_prompt.data,
                        app->active_display_prompt.len);
        }
        app->last_failed_image_count = img_cnt;
        for (size_t ii = 0; ii < img_cnt && ii < AI_VISION_MAX_IMAGES; ii++) {
            memcpy(app->last_failed_images[ii], img_copies[ii], PATH_MAX);
            app->last_failed_images[ii][PATH_MAX - 1] = '\0';
            app->last_failed_image_pasted[ii] = img_pasted ? img_pasted[ii] : false;
        }
        app->last_failed_history_len = pre_turn_hist_len;
        if (app->task_limits.auto_continue &&
            strcmp(rctx->stats.budget_reason, "max_segments") == 0) {
            char bmsg[256];
            snprintf(bmsg,
                     sizeof(bmsg),
                     "Segment limit reached (%d/%d segments). Send 'continue' to start a new turn with fresh budgets.",
                     rctx->stats.segments_used,
                     rctx->limits.max_segments);
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", bmsg);
        } else if (app->task_limits.auto_continue &&
                   strcmp(rctx->stats.budget_reason, "timeout") == 0) {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "",
                                 "Task timeout reached. Send 'continue' to start a new turn with refreshed budgets.");
        } else if (app->task_limits.auto_continue &&
                   strcmp(rctx->stats.budget_reason, "token_budget") == 0) {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "",
                                 "Task token budget reached. Send 'continue' to start a new turn with refreshed budgets.");
        } else if (app->task_limits.auto_continue &&
                   strcmp(rctx->stats.budget_reason, "cost_budget") == 0) {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "",
                                 "Task cost budget reached. Send 'continue' to start a new turn with refreshed budgets.");
        } else if (app->task_limits.auto_continue &&
                   strcmp(rctx->stats.budget_reason, "tool_budget") == 0) {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "",
                                 "Tool budget reached. Send 'continue' to start a new turn with refreshed budgets.");
        } else if (strstr(status->detail, "Max turns reached") != NULL ||
                   strstr(status->message, "Max iterations") != NULL) {
            tui_add_entry_locked(
                app,
                ENTRY_SYSTEM,
                "",
                "Turn limit reached without a final summary. Send 'continue' or raise max_turns (--max-turns N / pico-agent config set max_turns N).");
        } else {
            tui_add_entry_locked(
                app, ENTRY_SYSTEM, "", "Model call failed. Type /retry (or press Alt+R) to retry.");
        }
    }
    free(prompt_for_retry);
    int64_t dur_ms = (app->turn_started_ms > 0) ? (tui_monotonic_ms() - app->turn_started_ms) : 0;
    char    notify_copy[512];
    char    sid_copy[64];
    char    last_msg_copy[513] = {0};
    int     last_tok_copy = app->last_tokens;
    int     last_tool_calls_copy = app->last_tool_calls;
    snprintf(notify_copy, sizeof(notify_copy), "%s", app->notify_cmd);
    snprintf(sid_copy, sizeof(sid_copy), "%s", app->session_id);
    if (app->active_asst_acc.data && app->active_asst_acc.len > 0) {
        size_t take = app->active_asst_acc.len < 512 ? app->active_asst_acc.len : 512;
        memcpy(last_msg_copy, app->active_asst_acc.data, take);
        last_msg_copy[take] = '\0';
    }
    app->last_turn_was_cancelled = was_cancelled;
    app->turn_running = false;
    app->shell_mode = false;
    app->approval_pending = false;
    app->has_active_asst = false;
    app->has_active_think = false;
    app->active_plan_summary[0] = '\0';
    if (!app->has_running_subagents) {
        app->turn_plan_active = false;
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);

    if (app->enable_bell) {
        /* Smart turn-finished notification (JeikCode notify.rs port): terminal
         * native protocol when the terminal is unfocused, bell fallback
         * otherwise; gated on a 5s minimum turn duration. */
        pico_cli_notify_turn_finished(
            (long)dur_ms,
            5000,
            last_tool_calls_copy,
            (long)last_tok_copy,
            was_cancelled ? "cancelled" : (status->code == AI_RUNTIME_ERR_OK ? "ok" : "error"),
            STDOUT_FILENO);
    }
    coding_hooks_run_stop(ws_copy,
                          sid_copy,
                          was_cancelled ? "cancelled" : (status->code == AI_RUNTIME_ERR_OK ? "ok" : "error"),
                          last_tok_copy,
                          last_msg_copy);
    coding_hooks_run_notification(ws_copy,
                                  sid_copy,
                                  was_cancelled ? "turn_cancelled" : (status->code == AI_RUNTIME_ERR_OK ? "turn_complete" : "turn_error"),
                                  "tui",
                                  was_cancelled ? "Turn cancelled" : (status->code == AI_RUNTIME_ERR_OK ? "Turn completed" : "Turn failed"));
    if (notify_copy[0]) {
        pico_cli_fire_notify(notify_copy,
                             sid_copy,
                             ws_copy,
                             was_cancelled ? "cancelled" : (status->code == AI_RUNTIME_ERR_OK ? "ok" : "error"),
                             last_tok_copy,
                             last_msg_copy,
                             false);
    }

    ai_runtime_context_free(rctx);
    tui_refresh_git_summary(app);
    tui_wake(app);
}

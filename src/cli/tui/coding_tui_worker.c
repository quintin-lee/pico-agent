#include "cli/tui/coding_tui_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

void*
tui_turn_worker(void* arg)
{
    tui_app_t* app = (tui_app_t*)arg;

    char   ws_copy[PATH_MAX];
    char*  raw_prompt = NULL;
    char*  ss_hook_ctx = NULL;
    char   img_copies[AI_VISION_MAX_IMAGES][PATH_MAX];
    size_t img_cnt = 0;
    char   prov_copy[64] = {0};
    char   mod_copy[128] = {0};
    char   sid_copy_pre[64] = {0};
    char   plan_copy_pre[4096] = {0};
    char   touched_copy_pre[2048] = {0};
    int    ac_pct = 80;
    int    cfg_cw = 0;
    int    last_pt = 0;
    bool   ws_enabled = false;
    csilk_json_t* pre_hcopy = NULL;
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    snprintf(prov_copy, sizeof(prov_copy), "%s", app->provider);
    snprintf(mod_copy, sizeof(mod_copy), "%s", app->model);
    snprintf(sid_copy_pre, sizeof(sid_copy_pre), "%s", app->session_id);
    snprintf(plan_copy_pre, sizeof(plan_copy_pre), "%s", app->active_plan_json);
    if (app->session_start_hook_ctx) {
        ss_hook_ctx = app->session_start_hook_ctx;
        app->session_start_hook_ctx = NULL;
    }
    pico_undo_format_touched_files(&app->undo_stack, touched_copy_pre, sizeof(touched_copy_pre));
    ac_pct = coding_compact_resolve_threshold_pct(app->auto_compact_pct);
    cfg_cw = app->context_window;
    last_pt = app->last_prompt_tokens;
    ws_enabled = app->enable_web_search;
    raw_prompt = strdup(app->active_prompt.data ? app->active_prompt.data : "");
    img_cnt = app->pending_image_count;
    for (size_t ii = 0; ii < img_cnt && ii < AI_VISION_MAX_IMAGES; ii++) {
        snprintf(img_copies[ii], PATH_MAX, "%s", app->pending_images[ii]);
    }
    app->pending_image_count = 0;
    if (ac_pct > 0 && app->history && csilk_json_array_size(app->history) > 4) {
        int    eff_cw = coding_compact_resolve_context_window_for_model(cfg_cw, mod_copy);
        size_t est_tok = coding_compact_estimate_history_tokens(app->history);
        size_t eff_tok = coding_compact_effective_context_tokens(est_tok, last_pt);
        if ((int)((eff_tok * 100) / (size_t)eff_cw) >= ac_pct) {
            pre_hcopy = csilk_json_copy(app->history);
            snprintf(app->active_status_text, sizeof(app->active_status_text), "Auto-compacting context");
            app->dirty = true;
        }
    }
    pthread_mutex_unlock(&app->state_lock);

    if (pre_hcopy) {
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
        return NULL;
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

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    pthread_mutex_lock(&app->state_lock);
    rctx.user_id = 1;
    rctx.session_id = 0;
    rctx.enable_coding_tools = true;
    rctx.enable_web_search = ws_enabled;
    rctx.context_window = coding_compact_resolve_context_window_for_model(
        app->context_window, app->model);
    rctx.auto_compact_pct = app->auto_compact_pct;
    snprintf(rctx.compact_session_id, sizeof(rctx.compact_session_id), "%s", app->session_id);
    snprintf(rctx.active_plan_json, sizeof(rctx.active_plan_json), "%s", app->active_plan_json);
    if (!app->enable_subagents) {
        snprintf(rctx.disallowed_tools,
                 sizeof(rctx.disallowed_tools),
                 "delegate_task,spawn_agent,send_to_agent,send_input,wait_agent,wait,list_agents,close_agent,resume_agent,spawn_agents_on_csv");
    }
    if (!app->enable_memories || app->ephemeral) {
        size_t dl = strlen(rctx.disallowed_tools);
        snprintf(rctx.disallowed_tools + dl,
                 sizeof(rctx.disallowed_tools) - dl,
                 "%ssave_memory,list_memories,forget_memory",
                 dl > 0 ? "," : "");
    }
    if (app->subagent_auto_mode[0]) {
        snprintf(rctx.subagent_auto_mode,
                 sizeof(rctx.subagent_auto_mode),
                 "%s",
                 app->subagent_auto_mode);
    }
    snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", app->workspace_root);
    for (size_t ei = 0;
         ei < app->extra_writable_dir_count && ei < AI_MAX_EXTRA_WRITABLE_DIRS;
         ei++) {
        snprintf(rctx.extra_writable_dirs[ei],
                 sizeof(rctx.extra_writable_dirs[ei]),
                 "%s",
                 app->extra_writable_dirs[ei]);
    }
    rctx.extra_writable_dir_count = app->extra_writable_dir_count;
    rctx.sandbox_mode = app->sandbox;
    rctx.approval_policy = app->approval;
    rctx.plan_mode = app->plan_mode;
    rctx.approval_cache = &app->approval_cache;
    pico_coding_config_apply_task_limits(&rctx, app->max_turns, &app->task_limits);
    rctx.cancel_token = &app->turn_cancel;
    if (app->provider[0]) {
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "%s", app->provider);
    }
    if (app->model[0]) {
        snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", app->model);
    }
    if (app->reasoning_effort[0] && strcmp(app->reasoning_effort, "auto") != 0) {
        snprintf(rctx.reasoning_effort, sizeof(rctx.reasoning_effort), "%s", app->reasoning_effort);
    }
    coding_context_get_verbosity(rctx.model_verbosity, sizeof(rctx.model_verbosity));
    if (app->service_tier[0]) {
        snprintf(rctx.service_tier, sizeof(rctx.service_tier), "%s", app->service_tier);
    }
    if (app->reasoning_summary[0]) {
        snprintf(rctx.reasoning_summary, sizeof(rctx.reasoning_summary), "%s", app->reasoning_summary);
    }
    if (app->enable_thinking) {
        rctx.has_enable_thinking = true;
        rctx.enable_thinking = true;
    }

    size_t pre_turn_hist_len = csilk_json_array_size(app->history);
    pico_undo_begin_turn_git(&app->undo_stack,
                             pre_turn_hist_len,
                             app->active_display_prompt.data ? app->active_display_prompt.data
                                                             : app->active_prompt.data,
                             app->workspace_root);
    app->turn_had_patch_success = false;

    csilk_json_t* umsg = csilk_json_object();
    csilk_json_add_string(umsg, "role", "user");
    csilk_json_add_string(umsg, "content", expanded ? expanded : "");
    csilk_json_array_append(app->history, umsg);
    free(expanded);

    csilk_json_free(rctx.messages);
    rctx.messages = csilk_json_copy(app->history);
    sb_clear(&app->active_asst_acc);
    app->has_active_asst = false;
    app->has_active_think = false;
    pthread_mutex_unlock(&app->state_lock);

    ai_runtime_callbacks_t cbs = {
        .on_text_chunk = tui_on_text_chunk,
        .on_thinking_chunk = tui_on_thinking_chunk,
        .on_tool_call = tui_on_tool_call,
        .on_tool_result = tui_on_tool_result,
        .on_tool_output_chunk = tui_on_tool_output_chunk,
        .on_file_diff = tui_on_file_diff,
        .on_plan_update = tui_on_plan_update,
        .on_user_input_request = tui_on_user_input_request,
        .on_steer_poll = tui_on_steer_poll,
        .on_compact = tui_on_compact,
        .on_segment = tui_on_segment,
        .on_error = tui_on_error,
        .on_retry = tui_on_retry,
        .on_done = tui_on_done,
        .on_approval_request = tui_on_approval_request,
    };

    ai_runtime_status_t status = ai_runtime_execute_stream(NULL, &rctx, &cbs, app);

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
    if (rctx.compacted_history &&
        (status.code == AI_RUNTIME_ERR_OK ||
         (app->active_asst_acc.data && app->active_asst_acc.len > 0))) {
        csilk_json_free(app->history);
        app->history = rctx.compacted_history;
        rctx.compacted_history = NULL;
    }
    if (app->active_asst_acc.data && app->active_asst_acc.len > 0) {
        csilk_json_t* amsg = csilk_json_object();
        csilk_json_add_string(amsg, "role", "assistant");
        csilk_json_add_string(amsg, "content", app->active_asst_acc.data);
        csilk_json_array_append(app->history, amsg);
    } else if (status.code != AI_RUNTIME_ERR_OK) {
        tui_pop_trailing_user_locked(app);
    }
    tui_save_session_locked(app);
    bool    was_cancelled = (status.code == AI_RUNTIME_ERR_CANCELLED || app->turn_cancel);
    if (status.code == AI_RUNTIME_ERR_OK) {
        app->last_turn_failed = false;
        sb_clear(&app->last_failed_prompt);
        sb_clear(&app->last_failed_display_prompt);
        app->last_failed_image_count = 0;
        if (strcmp(rctx.stats.finish_reason, "budget") == 0) {
            char bmsg[256];
            if (!app->task_limits.auto_continue) {
                snprintf(bmsg,
                         sizeof(bmsg),
                         "Turn limit reached (%d/%d). Send 'continue' to keep going, or adjust max_turns (--max-turns N / pico-agent config set max_turns N).",
                         rctx.stats.iterations_done,
                         rctx.limits.max_iterations);
            } else if (strcmp(rctx.stats.budget_reason, "max_segments") == 0) {
                snprintf(bmsg,
                         sizeof(bmsg),
                         "Segment limit reached (%d/%d segments). Send 'continue' to start a new turn with fresh budgets.",
                         rctx.stats.segments_used,
                         rctx.limits.max_segments);
            } else if (strcmp(rctx.stats.budget_reason, "timeout") == 0) {
                snprintf(bmsg, sizeof(bmsg), "Task timeout reached. Send 'continue' to start a new turn with refreshed budgets.");
            } else if (strcmp(rctx.stats.budget_reason, "token_budget") == 0) {
                snprintf(bmsg, sizeof(bmsg), "Task token budget reached. Send 'continue' to start a new turn with refreshed budgets.");
            } else if (strcmp(rctx.stats.budget_reason, "cost_budget") == 0) {
                snprintf(bmsg, sizeof(bmsg), "Task cost budget reached. Send 'continue' to start a new turn with refreshed budgets.");
            } else if (strcmp(rctx.stats.budget_reason, "tool_budget") == 0) {
                snprintf(bmsg, sizeof(bmsg), "Tool budget reached. Send 'continue' to start a new turn with refreshed budgets.");
            } else {
                snprintf(bmsg,
                         sizeof(bmsg),
                         "Segment limit reached (%d/%d segments). Send 'continue' to start a new turn with fresh budgets.",
                         rctx.stats.segments_used,
                         rctx.limits.max_segments);
            }
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", bmsg);
        } else if (app->plan_mode) {
            tui_add_entry_locked(app,
                                 ENTRY_SYSTEM,
                                 "",
                                 "Plan ready — press Shift+Tab or /mode edit to execute.");
        }
    } else if (!was_cancelled) {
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
        }
        app->last_failed_history_len = pre_turn_hist_len;
        if (app->task_limits.auto_continue &&
            strcmp(rctx.stats.budget_reason, "max_segments") == 0) {
            char bmsg[256];
            snprintf(bmsg,
                     sizeof(bmsg),
                     "Segment limit reached (%d/%d segments). Send 'continue' to start a new turn with fresh budgets.",
                     rctx.stats.segments_used,
                     rctx.limits.max_segments);
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", bmsg);
        } else if (app->task_limits.auto_continue &&
                   strcmp(rctx.stats.budget_reason, "timeout") == 0) {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "",
                                 "Task timeout reached. Send 'continue' to start a new turn with refreshed budgets.");
        } else if (app->task_limits.auto_continue &&
                   strcmp(rctx.stats.budget_reason, "token_budget") == 0) {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "",
                                 "Task token budget reached. Send 'continue' to start a new turn with refreshed budgets.");
        } else if (app->task_limits.auto_continue &&
                   strcmp(rctx.stats.budget_reason, "cost_budget") == 0) {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "",
                                 "Task cost budget reached. Send 'continue' to start a new turn with refreshed budgets.");
        } else if (app->task_limits.auto_continue &&
                   strcmp(rctx.stats.budget_reason, "tool_budget") == 0) {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "",
                                 "Tool budget reached. Send 'continue' to start a new turn with refreshed budgets.");
        } else if (strstr(status.detail, "Max turns reached") != NULL ||
                   strstr(status.message, "Max iterations") != NULL) {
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
    bool    do_bell = (app->enable_bell && dur_ms >= 5000);
    char    notify_copy[512];
    char    sid_copy[64];
    char    last_msg_copy[513] = {0};
    int     last_tok_copy = app->last_tokens;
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

    if (do_bell) {
        ssize_t ignored_b = write(STDOUT_FILENO, "\x07", 1);
        (void)ignored_b;
    }
    coding_hooks_run_stop(ws_copy,
                          sid_copy,
                          was_cancelled ? "cancelled" : (status.code == AI_RUNTIME_ERR_OK ? "ok" : "error"),
                          last_tok_copy,
                          last_msg_copy);
    coding_hooks_run_notification(ws_copy,
                                  sid_copy,
                                  was_cancelled ? "turn_cancelled" : (status.code == AI_RUNTIME_ERR_OK ? "turn_complete" : "turn_error"),
                                  "tui",
                                  was_cancelled ? "Turn cancelled" : (status.code == AI_RUNTIME_ERR_OK ? "Turn completed" : "Turn failed"));
    if (notify_copy[0]) {
        pico_cli_fire_notify(notify_copy,
                             sid_copy,
                             ws_copy,
                             was_cancelled ? "cancelled" : (status.code == AI_RUNTIME_ERR_OK ? "ok" : "error"),
                             last_tok_copy,
                             last_msg_copy,
                             false);
    }

    ai_runtime_context_free(&rctx);
    tui_refresh_git_summary(app);
    tui_wake(app);
    return NULL;
}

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

void
tui_join_previous_worker(tui_app_t* app)
{
    pthread_mutex_lock(&app->state_lock);
    bool need_join = (!app->turn_running && app->turn_thread_valid);
    pthread_mutex_unlock(&app->state_lock);
    if (need_join) {
        pthread_join(app->turn_thread, NULL);
        pthread_mutex_lock(&app->state_lock);
        app->turn_thread_valid = false;
        pthread_mutex_unlock(&app->state_lock);
    }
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
tui_start_turn(tui_app_t* app, const char* prompt)
{
    tui_join_previous_worker(app);
    /* Snapshot subagents before locking state_lock to preserve lock ordering */
    coding_subagent_info_t pre_sa[CODING_SUBAGENT_MAX_SLOTS];
    size_t                 pre_sa_n = coding_subagent_list(pre_sa, CODING_SUBAGENT_MAX_SLOTS);
    pthread_mutex_lock(&app->state_lock);
    if (app->turn_running) {
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    app->turn_plan_active = false;
    app->turn_ignored_sa_count = 0;
    for (size_t si = 0; si < pre_sa_n && app->turn_ignored_sa_count < CODING_SUBAGENT_MAX_SLOTS; si++) {
        if (pre_sa[si].status != CODING_SUBAGENT_RUNNING && pre_sa[si].agent_id[0]) {
            size_t id_len = strnlen(pre_sa[si].agent_id, sizeof(app->turn_ignored_sa_ids[0]) - 1);
            memcpy(app->turn_ignored_sa_ids[app->turn_ignored_sa_count], pre_sa[si].agent_id, id_len);
            app->turn_ignored_sa_ids[app->turn_ignored_sa_count][id_len] = '\0';
            app->turn_ignored_sa_count++;
        }
    }
    sb_clear(&app->active_prompt);
    sb_append(&app->active_prompt, prompt);
    sb_clear(&app->active_display_prompt);
    sb_append(&app->active_display_prompt, prompt);
    tui_add_entry_locked(app, ENTRY_USER, "You", prompt);
    app->scroll_offset = 0;
    app->turn_cancel = false;
    app->turn_running = true;
    app->shell_mode = false;
    app->web_mode = false;
    app->compact_mode = false;
    app->turn_start_sec = time(NULL);
    app->turn_started_ms = tui_monotonic_ms();
    snprintf(app->active_status_text, sizeof(app->active_status_text), "Working");
    if (pthread_create(&app->turn_thread, NULL, tui_turn_worker, app) == 0) {
        app->turn_thread_valid = true;
    } else {
        app->turn_running = false;
        tui_add_entry_locked(app, ENTRY_ERROR, "Error", "Failed to spawn agent worker thread");
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}


void
tui_retry_last_failed_turn(tui_app_t* app)
{
    if (tui_is_running(app)) {
        tui_add_system_msg(app, "Cannot /retry while a task is running.");
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    if (!app->last_turn_failed || !app->last_failed_prompt.data || app->last_failed_prompt.len == 0) {
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, "No failed turn to retry.");
        return;
    }
    if (app->history && csilk_json_array_size(app->history) > app->last_failed_history_len) {
        csilk_json_t* trimmed = csilk_json_array();
        for (size_t i = 0; i < app->last_failed_history_len; i++) {
            csilk_json_t* item = csilk_json_array_get(app->history, i);
            if (item) {
                csilk_json_array_append(trimmed, csilk_json_copy(item));
            }
        }
        csilk_json_free(app->history);
        app->history = trimmed;
    }
    if (app->pending_image_count == 0 && app->last_failed_image_count > 0) {
        app->pending_image_count = app->last_failed_image_count;
        for (size_t ii = 0; ii < app->last_failed_image_count && ii < AI_VISION_MAX_IMAGES; ii++) {
            memcpy(app->pending_images[ii], app->last_failed_images[ii], PATH_MAX);
            app->pending_images[ii][PATH_MAX - 1] = '\0';
        }
    }
    char* retry_prompt = strdup(app->last_failed_prompt.data);
    app->last_turn_failed = false;
    pthread_mutex_unlock(&app->state_lock);
    if (retry_prompt) {
        tui_start_turn(app, retry_prompt);
        free(retry_prompt);
    }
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

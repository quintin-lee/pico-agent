#include "cli/tui/coding_tui_worker_priv.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void*
tui_turn_worker(void* arg)
{
    tui_app_t* app = (tui_app_t*)arg;

    char          ws_copy[PATH_MAX];
    char*         raw_prompt = NULL;
    char*         ss_hook_ctx = NULL;
    char          img_copies[AI_VISION_MAX_IMAGES][PATH_MAX];
    bool          img_pasted[AI_VISION_MAX_IMAGES];
    size_t        img_cnt = 0;
    char          prov_copy[64] = {0};
    char          mod_copy[128] = {0};
    char          sid_copy_pre[64] = {0};
    char          plan_copy_pre[4096] = {0};
    char          touched_copy_pre[2048] = {0};
    int           ac_pct = 80;
    int           cfg_cw = 0;
    int           last_pt = 0;
    bool          ws_enabled = false;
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
        img_pasted[ii] = app->pending_image_pasted[ii];
        app->pending_image_pasted[ii] = false;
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
        coding_tui_worker_priv_run_pre_turn_compact(app,
                                                    pre_hcopy,
                                                    prov_copy,
                                                    mod_copy,
                                                    ws_copy,
                                                    sid_copy_pre,
                                                    plan_copy_pre,
                                                    touched_copy_pre,
                                                    cfg_cw,
                                                    ac_pct);
    }

    char* expanded = NULL;
    char* prompt_for_retry = NULL;
    if (!coding_tui_worker_priv_expand_prompt(app,
                                              ws_copy,
                                              sid_copy_pre,
                                              prov_copy,
                                              mod_copy,
                                              raw_prompt,
                                              ss_hook_ctx,
                                              img_copies,
                                              img_cnt,
                                              &expanded,
                                              &prompt_for_retry)) {
        return NULL;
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
    coding_tui_worker_priv_finalize_turn(
        app, &rctx, &status, ws_copy, prompt_for_retry, img_copies, img_pasted, img_cnt, pre_turn_hist_len);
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
            app->pending_image_pasted[ii] = app->last_failed_image_pasted[ii];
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

#include "cli/app_server/app_server_priv.h"
#include "cli/app_server/app_server_turn_priv.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"

#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/model/vision.h"
#include "services/ai/runtime/loop.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void*
app_server_turn_priv_worker_thread(void* arg)
{
    app_srv_turn_job_t* job = (app_srv_turn_job_t*)arg;
    app_server_t*       srv = job->srv;

    csilk_json_t* started = csilk_json_object();
    csilk_json_add_string(started, "session_id", job->session_id);
    csilk_json_add_string(started, "workspace_root", job->workspace_root);
    app_srv_send_notification(srv, "turn/started", started);

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    rctx.user_id = 1;
    rctx.session_id = 0;
    rctx.enable_coding_tools = true;
    rctx.enable_web_search = job->enable_web_search;
    pthread_mutex_lock(&srv->state_lock);
    uint64_t gen_snap = srv->session_gen;
    bool sa_on = job->subagents_enabled;
    char sa_auto_copy[16];
    snprintf(sa_auto_copy, sizeof(sa_auto_copy), "%s", job->subagent_auto_mode[0] ? job->subagent_auto_mode : "auto");
    int    cfg_cw = job->context_window;
    int    cfg_ac_pct = job->auto_compact_pct;
    int    cfg_max_turns = job->max_turns;
    int    last_pt = srv->last_prompt_tokens;
    char   plan_copy[4096];
    char   touched_copy[2048];
    snprintf(plan_copy, sizeof(plan_copy), "%s", srv->active_plan_json);
    pico_undo_format_touched_files(&srv->undo_stack, touched_copy, sizeof(touched_copy));
    csilk_json_t* pre_hcopy = NULL;
    int ac_th = coding_compact_resolve_threshold_pct(cfg_ac_pct);
    int eff_cw = coding_compact_resolve_context_window_for_model(
        cfg_cw, job->model[0] ? job->model : job->fallback_model);
    if (ac_th > 0 && srv->history && csilk_json_array_size(srv->history) > 4) {
        size_t est_tok = coding_compact_estimate_history_tokens(srv->history);
        size_t eff_tok = coding_compact_effective_context_tokens(est_tok, last_pt);
        if ((int)((eff_tok * 100) / (size_t)eff_cw) >= ac_th) {
            pre_hcopy = csilk_json_copy(srv->history);
        }
    }
    pthread_mutex_unlock(&srv->state_lock);

    if (pre_hcopy) {
        coding_compact_options_t copts;
        coding_compact_options_init(&copts);
        copts.trigger = CODING_COMPACT_TRIGGER_AUTO;
        copts.provider = job->provider;
        copts.model = job->model;
        copts.workspace_root = job->workspace_root;
        copts.session_id = job->session_id;
        copts.active_plan_json = plan_copy;
        copts.modified_files_summary = touched_copy;
        copts.context_window = eff_cw;
        copts.auto_compact_pct = ac_th;
        copts.keep_min_messages = 4;
        copts.allow_llm = true;
        copts.run_hooks = true;
        copts.cancel_token = &srv->turn_cancel;
        coding_compact_result_t cres;
        if (coding_compact_history(&pre_hcopy, &copts, &cres) == 0 && cres.compacted) {
            bool committed = false;
            pthread_mutex_lock(&srv->state_lock);
            if (srv->session_gen == gen_snap) {
                csilk_json_free(srv->history);
                srv->history = pre_hcopy;
                srv->compact_count++;
                srv->last_prompt_tokens = 0;
                pre_hcopy = NULL;
                committed = true;
            }
            pthread_mutex_unlock(&srv->state_lock);
            if (committed) {
                app_srv_emit_session_compacted(srv,
                                       job->session_id,
                                       cres.trigger_name,
                                       cres.strategy_name,
                                       cres.messages_compacted,
                                       cres.tokens_before,
                                       cres.tokens_after,
                                       cres.summary);
            }
        }
        coding_compact_result_free(&cres);
        csilk_json_free(pre_hcopy);
    }

    rctx.context_window = eff_cw;
    rctx.auto_compact_pct = cfg_ac_pct;
    snprintf(rctx.compact_session_id, sizeof(rctx.compact_session_id), "%s", job->session_id);
    snprintf(rctx.active_plan_json, sizeof(rctx.active_plan_json), "%s", plan_copy);
    if (!sa_on) {
        snprintf(rctx.disallowed_tools,
                 sizeof(rctx.disallowed_tools),
                 "delegate_task,spawn_agent,send_to_agent,send_input,wait_agent,wait,list_agents,close_agent,resume_agent,spawn_agents_on_csv");
    }
    bool mem_on = job->memories_enabled;
    if (!mem_on) {
        size_t dl = strlen(rctx.disallowed_tools);
        snprintf(rctx.disallowed_tools + dl,
                 sizeof(rctx.disallowed_tools) - dl,
                 "%ssave_memory,list_memories,forget_memory",
                 dl > 0 ? "," : "");
    }
    snprintf(rctx.subagent_auto_mode, sizeof(rctx.subagent_auto_mode), "%s", sa_auto_copy);
    snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", job->workspace_root);
    for (size_t ei = 0;
         ei < job->extra_writable_dir_count && ei < AI_MAX_EXTRA_WRITABLE_DIRS;
         ei++) {
        snprintf(rctx.extra_writable_dirs[ei],
                 sizeof(rctx.extra_writable_dirs[ei]),
                 "%s",
                 job->extra_writable_dirs[ei]);
    }
    rctx.extra_writable_dir_count = job->extra_writable_dir_count;
    rctx.sandbox_mode = job->sandbox;
    rctx.approval_policy = job->approval;
    rctx.approval_cache = &srv->approval_cache;
    pico_coding_config_apply_task_limits(&rctx, cfg_max_turns, &job->task_limits);
    rctx.cancel_token = &srv->turn_cancel;
    if (job->provider[0]) {
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "%s", job->provider);
    }
    if (job->model[0]) {
        snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", job->model);
    }
    if (job->reasoning_effort[0] && strcmp(job->reasoning_effort, "auto") != 0) {
        snprintf(rctx.reasoning_effort, sizeof(rctx.reasoning_effort), "%s", job->reasoning_effort);
    }
    if (job->personality[0]) {
        coding_context_set_overrides(job->personality, NULL, NULL);
    }
    coding_context_get_verbosity(rctx.model_verbosity, sizeof(rctx.model_verbosity));
    coding_context_get_model_wire_opts(rctx.service_tier,
                                       sizeof(rctx.service_tier),
                                       rctx.reasoning_summary,
                                       sizeof(rctx.reasoning_summary));
    if (job->enable_thinking) {
        rctx.has_enable_thinking = true;
        rctx.enable_thinking = true;
    }

    char  ups_block[512] = {0};
    char* prompt_hook_ctx = NULL;
    if (!coding_hooks_run_user_prompt_submit(job->workspace_root,
                                             job->session_id,
                                             job->prompt,
                                             &prompt_hook_ctx,
                                             ups_block,
                                             sizeof(ups_block))) {
        csilk_json_t* ep = csilk_json_object();
        csilk_json_add_string(ep, "session_id", job->session_id);
        csilk_json_add_string(ep,
                              "message",
                              ups_block[0] ? ups_block : "Prompt blocked by UserPromptSubmit hook");
        app_srv_send_notification(srv, "turn/error", ep);
        free(prompt_hook_ctx);
        pthread_mutex_lock(&srv->state_lock);
        srv->turn_running = false;
        pthread_mutex_unlock(&srv->state_lock);
        csilk_json_t* dp = csilk_json_object();
        csilk_json_add_string(dp, "session_id", job->session_id);
        csilk_json_add_string(dp, "finish_reason", "blocked_by_hook");
        app_srv_send_notification(srv, "turn/done", dp);
        ai_runtime_context_free(&rctx);
        csilk_json_free(job->done_payload);
        free(job->prompt);
        free(job->accumulated);
        free(job);
        app_srv_release(srv);
        return NULL;
    }

    char* image_ctx = NULL;
    if (job->image_count > 0) {
        const char* img_ptrs[AI_VISION_MAX_IMAGES];
        for (size_t ii = 0; ii < job->image_count && ii < AI_VISION_MAX_IMAGES; ii++) {
            img_ptrs[ii] = job->image_paths[ii];
        }
        char img_err[256] = {0};
        if (coding_image_analyze_files(img_ptrs,
                                       job->image_count,
                                       job->prompt,
                                       job->provider[0] ? job->provider : NULL,
                                       job->model[0] ? job->model : NULL,
                                       &image_ctx,
                                       img_err,
                                       sizeof(img_err)) != 0) {
            csilk_json_t* wp = csilk_json_object();
            csilk_json_add_string(wp, "session_id", job->session_id);
            csilk_json_add_string(wp, "message", img_err[0] ? img_err : "image analysis failed");
            app_srv_send_notification(srv, "turn/error", wp);
            free(image_ctx);
            image_ctx = NULL;
        }
    }

    char* eff_user_prompt = NULL;
    const char* user_content = job->prompt;
    if ((prompt_hook_ctx && prompt_hook_ctx[0]) || (image_ctx && image_ctx[0])) {
        size_t need = strlen(user_content) +
                      (prompt_hook_ctx ? strlen(prompt_hook_ctx) : 0) +
                      (image_ctx ? strlen(image_ctx) : 0) + 96;
        eff_user_prompt = (char*)malloc(need);
        if (eff_user_prompt) {
            size_t pos = (size_t)snprintf(eff_user_prompt, need, "%s", user_content);
            if (image_ctx && image_ctx[0] && pos < need) {
                pos += (size_t)snprintf(eff_user_prompt + pos,
                                        need - pos,
                                        "\n\n[ATTACHED IMAGES ANALYSIS]\n%s",
                                        image_ctx);
            }
            if (prompt_hook_ctx && prompt_hook_ctx[0] && pos < need) {
                snprintf(eff_user_prompt + pos,
                         need - pos,
                         "\n\n[PROMPT HOOK CONTEXT]\n%s",
                         prompt_hook_ctx);
            }
            user_content = eff_user_prompt;
        }
    }
    free(image_ctx);
    free(prompt_hook_ctx);

    pthread_mutex_lock(&srv->state_lock);
    pico_undo_begin_turn_git(
        &srv->undo_stack, csilk_json_array_size(srv->history), user_content, srv->workspace_root);
    csilk_json_t* umsg = csilk_json_object();
    csilk_json_add_string(umsg, "role", "user");
    csilk_json_add_string(umsg, "content", user_content);
    csilk_json_array_append(srv->history, umsg);
    csilk_json_t* hist_copy = csilk_json_copy(srv->history);
    pthread_mutex_unlock(&srv->state_lock);
    free(eff_user_prompt);

    csilk_json_free(rctx.messages);
    rctx.messages = hist_copy;

    ai_runtime_callbacks_t cbs;
    app_srv_fill_turn_callbacks(&cbs);

    ai_runtime_status_t status = ai_runtime_execute_stream(NULL, &rctx, &cbs, job);

    coding_hooks_run_stop(job->workspace_root,
                          job->session_id,
                          job->srv->turn_cancel ? "cancelled" : (status.code == AI_RUNTIME_ERR_OK ? "ok" : "error"),
                          rctx.stats.total_tokens,
                          job->accumulated ? job->accumulated : "");
    coding_hooks_run_notification(
        job->workspace_root,
        job->session_id,
        job->srv->turn_cancel ? "turn_cancelled" : (status.code == AI_RUNTIME_ERR_OK ? "turn_complete" : "turn_error"),
        "app-server",
        job->srv->turn_cancel ? "Turn cancelled" : (status.code == AI_RUNTIME_ERR_OK ? "Turn completed" : "Turn failed"));

    pthread_mutex_lock(&srv->state_lock);
    bool same_session = (srv->session_gen == gen_snap);
    if (same_session) {
        if (job->had_patch_success) {
            pico_undo_mark_mutation(&srv->undo_stack);
        }
        pico_undo_commit_turn(&srv->undo_stack);
        if (rctx.compacted_history &&
            (status.code == AI_RUNTIME_ERR_OK || (job->accumulated && job->accumulated[0]))) {
            csilk_json_free(srv->history);
            srv->history = rctx.compacted_history;
            rctx.compacted_history = NULL;
        }
        if (job->accumulated && job->accumulated[0]) {
            csilk_json_t* amsg = csilk_json_object();
            csilk_json_add_string(amsg, "role", "assistant");
            csilk_json_add_string(amsg, "content", job->accumulated);
            csilk_json_array_append(srv->history, amsg);
        } else if (status.code != AI_RUNTIME_ERR_OK && srv->history && csilk_json_is_array(srv->history)) {
            size_t hn = csilk_json_array_size(srv->history);
            if (hn > 0) {
                csilk_json_t* last = csilk_json_array_get(srv->history, hn - 1);
                const char*   role = last ? csilk_json_get_string(last, "role") : NULL;
                if (role && strcmp(role, "user") == 0) {
                    csilk_json_t* next = csilk_json_array();
                    for (size_t i = 0; i + 1 < hn; i++) {
                        csilk_json_t* item = csilk_json_array_get(srv->history, i);
                        if (item) {
                            csilk_json_array_append(next, csilk_json_copy(item));
                        }
                    }
                    csilk_json_free(srv->history);
                    srv->history = next;
                }
            }
        }
        if (srv->history && csilk_json_array_size(srv->history) > 0) {
            pico_cli_session_meta_t smeta;
            memset(&smeta, 0, sizeof(smeta));
            snprintf(smeta.id, sizeof(smeta.id), "%s", srv->session_id);
            snprintf(smeta.title, sizeof(smeta.title), "%s", srv->session_title);
            snprintf(smeta.workspace_root, sizeof(smeta.workspace_root), "%s", srv->workspace_root);
            snprintf(smeta.provider, sizeof(smeta.provider), "%s", job->provider[0] ? job->provider : srv->coding_cfg.provider);
            snprintf(smeta.model, sizeof(smeta.model), "%s", job->model[0] ? job->model : srv->coding_cfg.model);
            snprintf(smeta.reasoning_effort, sizeof(smeta.reasoning_effort), "%s", job->reasoning_effort[0] ? job->reasoning_effort : srv->coding_cfg.reasoning_effort);
            smeta.sandbox = srv->sandbox;
            smeta.approval = srv->approval;
            smeta.updated_at = (int64_t)time(NULL);
            smeta.total_tokens = rctx.stats.total_tokens;
            smeta.prompt_tokens = rctx.stats.prompt_tokens;
            smeta.completion_tokens = rctx.stats.completion_tokens;
            smeta.cached_tokens = rctx.stats.cached_tokens;
            smeta.reasoning_tokens = rctx.stats.reasoning_tokens;
            smeta.compact_count = srv->compact_count;
            smeta.last_prompt_tokens = srv->last_prompt_tokens;
            smeta.total_cost = rctx.stats.total_cost;
            if (rctx.stats.last_response_id[0]) {
                snprintf(smeta.last_response_id, sizeof(smeta.last_response_id), "%s", rctx.stats.last_response_id);
            }
            pico_cli_session_save(&smeta, srv->history);
        }
    }
    srv->turn_running = false;
    csilk_json_t* done_payload = job->done_payload;
    job->done_payload = NULL;
    pthread_mutex_unlock(&srv->state_lock);

    if (!done_payload) {
        done_payload = csilk_json_object();
        csilk_json_add_string(done_payload, "session_id", job->session_id);
        csilk_json_add_string(done_payload,
                              "finish_reason",
                              srv->turn_cancel ? "cancelled"
                                               : (status.code == AI_RUNTIME_ERR_OK ? "stop" : "error"));
    }
    app_srv_send_notification(srv, "turn/done", done_payload);

    ai_runtime_context_free(&rctx);
    free(job->prompt);
    free(job->accumulated);
    free(job);
    app_srv_release(srv);
    return NULL;
}

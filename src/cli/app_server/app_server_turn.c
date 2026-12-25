#include "cli/app_server/app_server_priv.h"
#include "cli/app_server/app_server_turn_priv.h"
#include "cli/config/coding_config.h"

#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/model/vision.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* RPC handlers                                                               */
/* -------------------------------------------------------------------------- */

void
app_srv_handle_turn_start(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* prompt = params ? csilk_json_get_string(params, "prompt") : NULL;
    char*       input_prompt_owned = NULL;
    char        extra_imgs[AI_VISION_MAX_IMAGES][PATH_MAX];
    size_t      extra_img_cnt = 0;

    if ((!prompt || !prompt[0]) && params) {
        const csilk_json_t* inp = csilk_json_get(params, "input");
        if (inp && csilk_json_is_string(inp)) {
            prompt = csilk_json_string_value(inp);
        } else if (inp && csilk_json_is_array(inp)) {
            size_t cap = 256;
            size_t len = 0;
            input_prompt_owned = (char*)malloc(cap);
            if (input_prompt_owned) {
                input_prompt_owned[0] = '\0';
                size_t n = csilk_json_array_size(inp);
                for (size_t i = 0; i < n; i++) {
                    const csilk_json_t* it = csilk_json_array_get(inp, i);
                    if (!it || !csilk_json_is_object(it)) {
                        continue;
                    }
                    const char* ty = csilk_json_get_string(it, "type");
                    if (ty && strcmp(ty, "text") == 0) {
                        const char* tx = csilk_json_get_string(it, "text");
                        if (tx && tx[0]) {
                            size_t tl = strlen(tx);
                            if (len + tl + 2 > cap) {
                                size_t ncap = (cap * 2) + tl + 2;
                                char*  nb = (char*)realloc(input_prompt_owned, ncap);
                                if (nb) {
                                    input_prompt_owned = nb;
                                    cap = ncap;
                                }
                            }
                            if (len + tl + 2 <= cap) {
                                if (len > 0) {
                                    input_prompt_owned[len++] = '\n';
                                }
                                memcpy(input_prompt_owned + len, tx, tl);
                                len += tl;
                                input_prompt_owned[len] = '\0';
                            }
                        }
                    } else if (ty && strcmp(ty, "localImage") == 0) {
                        const char* ip = csilk_json_get_string(it, "path");
                        if (ip && ip[0]) {
                            if (extra_img_cnt >= AI_VISION_MAX_IMAGES) {
                                free(input_prompt_owned);
                                app_srv_send_error_with_id(srv, id_node, -32602, "too many images attached");
                                return;
                            }
                            snprintf(extra_imgs[extra_img_cnt++], PATH_MAX, "%s", ip);
                        }
                    }
                }
                if (input_prompt_owned[0]) {
                    prompt = input_prompt_owned;
                }
            }
        }
    }

    const csilk_json_t* imgs = params ? csilk_json_get_array(params, "images") : NULL;
    size_t              raw_img_total = extra_img_cnt + (imgs && csilk_json_is_array(imgs) ? csilk_json_array_size(imgs) : 0);
    if (raw_img_total > AI_VISION_MAX_IMAGES) {
        free(input_prompt_owned);
        app_srv_send_error_with_id(srv, id_node, -32602, "too many images attached");
        return;
    }
    char   validated_imgs[AI_VISION_MAX_IMAGES][PATH_MAX];
    size_t validated_img_cnt = 0;
    if (imgs && csilk_json_is_array(imgs)) {
        size_t in = csilk_json_array_size(imgs);
        for (size_t i = 0; i < in; i++) {
            const char* raw_p = csilk_json_string_value(csilk_json_array_get(imgs, i));
            if (!raw_p || !raw_p[0]) {
                free(input_prompt_owned);
                app_srv_send_error_with_id(srv, id_node, -32602, "invalid image path");
                return;
            }
            char resolved[PATH_MAX];
            char ierr[256] = {0};
            struct stat st;
            if (coding_resolve_path(srv->workspace_root, raw_p, false, true, false,
                                    resolved, sizeof(resolved), ierr, sizeof(ierr)) != 0 ||
                stat(resolved, &st) != 0 || !S_ISREG(st.st_mode) || access(resolved, R_OK) != 0) {
                free(input_prompt_owned);
                app_srv_send_error_with_id(srv, id_node, -32602, "image path must be a readable regular file");
                return;
            }
            snprintf(validated_imgs[validated_img_cnt++], PATH_MAX, "%s", resolved);
        }
    }
    for (size_t i = 0; i < extra_img_cnt; i++) {
        char resolved[PATH_MAX];
        char ierr[256] = {0};
        struct stat st;
        if (coding_resolve_path(srv->workspace_root, extra_imgs[i], false, true, false,
                                resolved, sizeof(resolved), ierr, sizeof(ierr)) != 0 ||
            stat(resolved, &st) != 0 || !S_ISREG(st.st_mode) || access(resolved, R_OK) != 0) {
            free(input_prompt_owned);
            app_srv_send_error_with_id(srv, id_node, -32602, "localImage path must be a readable regular file");
            return;
        }
        snprintf(validated_imgs[validated_img_cnt++], PATH_MAX, "%s", resolved);
    }
    if ((!prompt || !prompt[0]) && validated_img_cnt == 0) {
        free(input_prompt_owned);
        app_srv_send_error_with_id(srv, id_node, -32602, "prompt or images is required");
        return;
    }

    char req_personality[24] = {0};
    const csilk_json_t* pnode = params ? csilk_json_get(params, "personality") : NULL;
    if (pnode && !csilk_json_is_null(pnode)) {
        const char* ps = csilk_json_is_string(pnode) ? csilk_json_string_value(pnode) : NULL;
        if (!ps || !ps[0]) {
            free(input_prompt_owned);
            app_srv_send_error_with_id(srv, id_node, -32602, "personality must be pragmatic, friendly, or terse");
            return;
        }
        if (strcasecmp(ps, "pragmatic") == 0) snprintf(req_personality, sizeof(req_personality), "pragmatic");
        else if (strcasecmp(ps, "friendly") == 0) snprintf(req_personality, sizeof(req_personality), "friendly");
        else if (strcasecmp(ps, "terse") == 0) snprintf(req_personality, sizeof(req_personality), "terse");
        else {
            free(input_prompt_owned);
            app_srv_send_error_with_id(srv, id_node, -32602, "personality must be pragmatic, friendly, or terse");
            return;
        }
    }

    bool has_req_ws = false;
    bool req_ws_val = false;
    const csilk_json_t* wsnode = params ? csilk_json_get(params, "web_search") : NULL;
    if (!wsnode && params) wsnode = csilk_json_get(params, "webSearch");
    if (wsnode && !csilk_json_is_null(wsnode)) {
        if (!csilk_json_is_bool(wsnode)) {
            free(input_prompt_owned);
            app_srv_send_error_with_id(srv, id_node, -32602, "web_search must be a boolean");
            return;
        }
        has_req_ws = true;
        req_ws_val = csilk_json_bool_value(wsnode);
        if (req_ws_val) {
            pico_config_requirements_t reqs;
            char rerr[256] = {0};
            if (pico_coding_requirements_load(&reqs, srv->strict_config, rerr, sizeof(rerr)) != 0 ||
                (reqs.loaded && !pico_coding_requirements_allows_web_search(&reqs, "live"))) {
                free(input_prompt_owned);
                app_srv_send_error_with_id(srv, id_node, -32003,
                                           rerr[0] ? rerr : "web_search disallowed by requirements");
                return;
            }
        }
    }

    pthread_mutex_lock(&srv->state_lock);
    if (srv->shutdown_requested) {
        pthread_mutex_unlock(&srv->state_lock);
        free(input_prompt_owned);
        app_srv_send_error_with_id(srv, id_node, -32000, "server is shutting down");
        return;
    }
    if (srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        free(input_prompt_owned);
        app_srv_send_error_with_id(srv, id_node, -32001, "a turn is already running");
        return;
    }

    app_srv_turn_job_t* job = (app_srv_turn_job_t*)calloc(1, sizeof(*job));
    if (!job) {
        pthread_mutex_unlock(&srv->state_lock);
        free(input_prompt_owned);
        app_srv_send_error_with_id(srv, id_node, -32000, "out of memory");
        return;
    }
    job->srv = srv;
    const char* sid = csilk_json_get_string(params, "session_id");
    if (!sid || !sid[0]) {
        sid = csilk_json_get_string(params, "threadId");
    }
    snprintf(job->session_id, sizeof(job->session_id), "%s", (sid && sid[0]) ? sid : srv->session_id);
    job->prompt = strdup((prompt && prompt[0]) ? prompt : "");
    free(input_prompt_owned);
    if (!job->prompt) {
        pthread_mutex_unlock(&srv->state_lock);
        free(job);
        app_srv_send_error_with_id(srv, id_node, -32000, "out of memory");
        return;
    }
    for (size_t i = 0; i < validated_img_cnt; i++) {
        memcpy(job->image_paths[job->image_count++], validated_imgs[i], PATH_MAX);
    }
    const char* prov = csilk_json_get_string(params, "provider");
    const char* model = csilk_json_get_string(params, "model");
    const char* effort = csilk_json_get_string(params, "reasoning_effort");
    if (prov && prov[0]) {
        snprintf(job->provider, sizeof(job->provider), "%s", prov);
    }
    if (model && model[0]) {
        snprintf(job->model, sizeof(job->model), "%s", model);
    }
    if (effort && effort[0]) {
        snprintf(job->reasoning_effort, sizeof(job->reasoning_effort), "%s", effort);
    } else if (srv->coding_cfg.reasoning_effort[0]) {
        snprintf(job->reasoning_effort, sizeof(job->reasoning_effort), "%s", srv->coding_cfg.reasoning_effort);
    }
    if (req_personality[0]) {
        snprintf(job->personality, sizeof(job->personality), "%s", req_personality);
    } else if (srv->coding_cfg.personality[0]) {
        snprintf(job->personality, sizeof(job->personality), "%s", srv->coding_cfg.personality);
    }
    job->enable_thinking = (csilk_json_get_bool(params, "enable_thinking") != 0);
    job->enable_web_search = has_req_ws ? req_ws_val : srv->enable_web_search;
    snprintf(job->workspace_root, sizeof(job->workspace_root), "%s", srv->workspace_root);
    for (size_t ei = 0;
         ei < srv->extra_writable_dir_count && ei < AI_MAX_EXTRA_WRITABLE_DIRS;
         ei++) {
        snprintf(job->extra_writable_dirs[ei],
                 sizeof(job->extra_writable_dirs[ei]),
                 "%s",
                 srv->extra_writable_dirs[ei]);
    }
    job->extra_writable_dir_count = srv->extra_writable_dir_count;
    job->sandbox = srv->sandbox;
    const char* sb_ovr = csilk_json_get_string(params, "sandbox_mode");
    if (sb_ovr && sb_ovr[0]) {
        ai_sandbox_mode_t req_sb = ai_sandbox_mode_from_string(sb_ovr);
        /* Only allow tightening sandbox per-turn (e.g. read-only for review/start) */
        if (req_sb < srv->sandbox) {
            job->sandbox = req_sb;
        }
    }
    job->approval = srv->approval;
    job->task_limits = pico_coding_config_extract_task_limits(&srv->coding_cfg);
    job->max_turns = srv->coding_cfg.max_turns;
    job->context_window = srv->coding_cfg.context_window;
    job->auto_compact_pct = srv->coding_cfg.auto_compact_pct;
    job->subagents_enabled = !srv->coding_cfg.has_subagents_enabled || srv->coding_cfg.subagents_enabled;
    job->memories_enabled = srv->coding_cfg.has_memories_enabled ? srv->coding_cfg.memories_enabled : true;
    snprintf(job->subagent_auto_mode,
             sizeof(job->subagent_auto_mode),
             "%s",
             srv->coding_cfg.has_subagent_auto_mode ? srv->coding_cfg.subagent_auto_mode : "auto");
    snprintf(job->fallback_model, sizeof(job->fallback_model), "%s", srv->coding_cfg.model);

    srv->turn_cancel = false;
    srv->turn_running = true;
    app_srv_retain(srv);
    if (pthread_create(&srv->turn_thread, NULL, app_server_turn_priv_worker_thread, job) != 0) {
        app_srv_release(srv);
        srv->turn_running = false;
        pthread_mutex_unlock(&srv->state_lock);
        free(job->prompt);
        free(job);
        app_srv_send_error_with_id(srv, id_node, -32000, "failed to start worker thread");
        return;
    }
    pthread_detach(srv->turn_thread);
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "accepted", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_turn_cancel(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    srv->turn_cancel = true;
    pthread_cond_broadcast(&srv->approval_cond);
    pthread_mutex_unlock(&srv->state_lock);
    (void)coding_subagent_cancel("all", NULL, 0);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "cancelled", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_approval_respond(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* req_id = params ? csilk_json_get_string(params, "request_id") : NULL;
    const char* dec_s = params ? csilk_json_get_string(params, "decision") : NULL;
    const char* feedback = params ? csilk_json_get_string(params, "feedback") : NULL;
    if (!req_id || !req_id[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "request_id is required");
        return;
    }

    bool matched = false;
    pthread_mutex_lock(&srv->state_lock);
    for (int i = 0; i < APP_MAX_PENDING_APPROVALS; i++) {
        if (srv->approvals[i].active && strcmp(srv->approvals[i].request_id, req_id) == 0) {
            srv->approvals[i].decision = ai_approval_decision_from_string(dec_s);
            if (feedback && feedback[0]) {
                snprintf(srv->approvals[i].feedback,
                         sizeof(srv->approvals[i].feedback),
                         "%s",
                         feedback);
            }
            srv->approvals[i].resolved = true;
            matched = true;
            pthread_cond_broadcast(&srv->approval_cond);
            break;
        }
    }
    pthread_mutex_unlock(&srv->state_lock);

    if (!matched) {
        app_srv_send_error_with_id(srv, id_node, -32004, "approval request not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_turn_steer(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* msg = params ? csilk_json_get_string(params, "message") : NULL;
    if (!msg || !msg[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "message is required");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    if (!srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        app_srv_send_error_with_id(srv, id_node, -32002, "no active turn to steer");
        return;
    }
    snprintf(srv->steer_buf, sizeof(srv->steer_buf), "%s", msg);
    srv->steer_pending = true;
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "queued", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_input_respond(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* req_id = params ? csilk_json_get_string(params, "request_id") : NULL;
    bool        cancelled = params ? csilk_json_as_bool(csilk_json_get(params, "cancelled"), false) : false;
    if (!req_id || !req_id[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "request_id is required");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    if (!srv->input_active || strcmp(srv->input_request_id, req_id) != 0) {
        pthread_mutex_unlock(&srv->state_lock);
        app_srv_send_error_with_id(srv, id_node, -32004, "unknown or expired input request_id");
        return;
    }
    srv->input_cancelled = cancelled;
    if (!cancelled) {
        const csilk_json_t* ans = csilk_json_get(params, "answers");
        if (ans && csilk_json_is_object(ans)) {
            char* s = csilk_json_serialize(ans, NULL);
            snprintf(srv->input_answers_json, sizeof(srv->input_answers_json), "%s", s ? s : "{}");
            free(s);
        } else if (ans && csilk_json_is_string(ans)) {
            snprintf(srv->input_answers_json, sizeof(srv->input_answers_json), "%s", csilk_json_string_value(ans));
        } else {
            snprintf(srv->input_answers_json, sizeof(srv->input_answers_json), "{}");
        }
    }
    srv->input_resolved = true;
    pthread_cond_broadcast(&srv->approval_cond);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

#include "cli/app_server/host/thread_host_priv.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"
#include "services/ai/model/vision.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static bool
parse_turn_input(const csilk_json_t* params,
                 char**              out_prompt,
                 char                out_imgs[AI_VISION_MAX_IMAGES][PATH_MAX],
                 size_t*             out_img_cnt,
                 char                out_personality[24],
                 bool*               out_has_ws,
                 bool*               out_ws,
                 int*                out_err_code,
                 char*               err_buf,
                 size_t              err_cap)
{
    *out_prompt = NULL;
    *out_img_cnt = 0;
    out_personality[0] = '\0';
    *out_has_ws = false;
    *out_ws = false;
    *out_err_code = -32602;
    const csilk_json_t* pn = csilk_json_get(params, "personality");
    if (pn && !csilk_json_is_null(pn)) {
        const char* ps = csilk_json_is_string(pn) ? csilk_json_string_value(pn) : NULL;
        if (ps && strcasecmp(ps, "pragmatic") == 0) snprintf(out_personality, 24, "pragmatic");
        else if (ps && strcasecmp(ps, "friendly") == 0) snprintf(out_personality, 24, "friendly");
        else if (ps && strcasecmp(ps, "terse") == 0) snprintf(out_personality, 24, "terse");
        else { snprintf(err_buf, err_cap, "personality must be pragmatic, friendly, or terse"); return false; }
    }
    const csilk_json_t* wn = csilk_json_get(params, "webSearch");
    if (wn && !csilk_json_is_null(wn)) {
        if (!csilk_json_is_bool(wn)) { snprintf(err_buf, err_cap, "webSearch must be a boolean"); return false; }
        *out_has_ws = true;
        *out_ws = csilk_json_bool_value(wn);
    }
    const csilk_json_t* inp = csilk_json_get_array(params, "input");
    if (!inp || !csilk_json_is_array(inp)) {
        snprintf(err_buf, err_cap, "input array is required");
        return false;
    }
    size_t cap = 256, len = 0;
    char* text = (char*)malloc(cap);
    if (!text) {
        snprintf(err_buf, err_cap, "out of memory");
        return false;
    }
    text[0] = '\0';

    size_t n = csilk_json_array_size(inp);
    size_t icnt = 0;
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* it = csilk_json_array_get(inp, i);
        const char* ty = it ? csilk_json_get_string(it, "type") : NULL;
        if (!ty) {
            free(text);
            snprintf(err_buf, err_cap, "input item missing type");
            return false;
        }
        if (strcmp(ty, "text") == 0) {
            const char* tx = csilk_json_get_string(it, "text");
            if (tx && tx[0]) {
                size_t tl = strlen(tx);
                if (len + tl + 2 > cap) {
                    size_t ncap = cap * 2 + tl + 2;
                    char* nb = (char*)realloc(text, ncap);
                    if (!nb) { free(text); snprintf(err_buf, err_cap, "out of memory"); return false; }
                    text = nb;
                    cap = ncap;
                }
                if (len > 0) text[len++] = '\n';
                memcpy(text + len, tx, tl);
                len += tl;
                text[len] = '\0';
            }
        } else if (strcmp(ty, "localImage") == 0) {
            const char* path = csilk_json_get_string(it, "path");
            if (!path || !path[0]) {
                free(text);
                snprintf(err_buf, err_cap, "localImage requires non-empty path");
                return false;
            }
            if (icnt >= AI_VISION_MAX_IMAGES) {
                free(text);
                snprintf(err_buf, err_cap, "too many localImage attachments (max %d)", AI_VISION_MAX_IMAGES);
                return false;
            }
            struct stat st;
            if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || access(path, R_OK) != 0) {
                free(text);
                snprintf(err_buf, err_cap, "localImage path must be an existing readable regular file");
                return false;
            }
            snprintf(out_imgs[icnt++], PATH_MAX, "%s", path);
        } else {
            free(text);
            snprintf(err_buf, err_cap, "unsupported input item type: %s", ty);
            return false;
        }
    }
    if (len == 0 && icnt == 0) {
        free(text);
        snprintf(err_buf, err_cap, "input must contain non-empty text or localImage");
        return false;
    }
    *out_prompt = text;
    *out_img_cnt = icnt;
    return true;
}

void
th_handle_turn_start(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    if (!tid || !tid[0] || !pico_cli_session_is_safe_id(tid)) {
        th_send_error(h, id_node, -32602, "valid threadId is required");
        return;
    }
    char* prompt = NULL;
    char imgs[AI_VISION_MAX_IMAGES][PATH_MAX];
    size_t img_cnt = 0;
    char personality[24] = {0};
    bool has_ws = false, req_ws = false;
    int perr_code = -32602;
    char perr[256] = {0};
    if (!parse_turn_input(params, &prompt, imgs, &img_cnt, personality, &has_ws, &req_ws, &perr_code, perr, sizeof(perr))) {
        th_send_error(h, id_node, perr_code, perr);
        return;
    }
    if (has_ws && req_ws) {
        pico_config_requirements_t reqs;
        if (pico_coding_requirements_load(&reqs, h->opts.strict_config, perr, sizeof(perr)) != 0 ||
            (reqs.loaded && !pico_coding_requirements_allows_web_search(&reqs, "live"))) {
            free(prompt);
            th_send_error(h, id_node, -32003, perr[0] ? perr : "webSearch disallowed by requirements");
            return;
        }
    }

    char cwd[PATH_MAX] = {0};
    pthread_mutex_lock(&h->lock);
    th_refresh_session_cache_locked(h, false);
    for (size_t i = 0; i < h->cache_count; i++) {
        if (strcmp(h->cache[i].thread_id, tid) == 0) {
            snprintf(cwd, sizeof(cwd), "%s", h->cache[i].workspace_root);
            break;
        }
    }
    pthread_mutex_unlock(&h->lock);
    if (!cwd[0]) {
        free(prompt);
        th_send_error(h, id_node, -32004, "thread not found");
        return;
    }

    th_worker_t* w = NULL;
    char werr[256] = {0};
    if (th_worker_ensure(h, tid, cwd, &w, werr, sizeof(werr)) != 0) {
        free(prompt);
        th_send_error(h, id_node, -32000, werr[0] ? werr : "failed to start worker");
        return;
    }

    pthread_mutex_lock(&h->lock);
    h->seq++;
    unsigned tseq = h->seq;
    pthread_mutex_unlock(&h->lock);
    char turn_id[64];
    snprintf(turn_id, sizeof(turn_id), "turn_%lld_%u", (long long)time(NULL), tseq);

    pthread_mutex_lock(&w->state_lock);
    if (w->state != TH_WORKER_IDLE || w->turn_start_pending) {
        pthread_mutex_unlock(&w->state_lock);
        th_worker_release(w);
        free(prompt);
        th_send_error(h, id_node, -32001, "thread already has an active turn");
        return;
    }
    w->state = TH_WORKER_RUNNING;
    w->turn_start_pending = true;
    w->turn_had_error = false;
    w->last_turn_error = false;
    snprintf(w->active_turn_id, sizeof(w->active_turn_id), "%s", turn_id);
    w->last_active_ms = th_now_ms();
    pthread_mutex_unlock(&w->state_lock);

    csilk_json_t* wp = csilk_json_object();
    csilk_json_add_string(wp, "session_id", tid);
    csilk_json_add_string(wp, "prompt", prompt);
    free(prompt);
    if (img_cnt > 0) {
        csilk_json_t* iarr = csilk_json_array();
        for (size_t i = 0; i < img_cnt; i++) {
            csilk_json_array_append(iarr, csilk_json_string_new(imgs[i]));
        }
        csilk_json_add_array(wp, "images", iarr);
    }
    const char* model = csilk_json_get_string(params, "model");
    const char* provider = csilk_json_get_string(params, "provider");
    const char* effort = csilk_json_get_string(params, "reasoningEffort");
    if (model && model[0]) csilk_json_add_string(wp, "model", model);
    if (provider && provider[0]) csilk_json_add_string(wp, "provider", provider);
    if (effort && effort[0]) csilk_json_add_string(wp, "reasoning_effort", effort);
    if (personality[0]) csilk_json_add_string(wp, "personality", personality);
    if (has_ws) csilk_json_add_bool(wp, "web_search", req_ws);

    csilk_json_t* wres = NULL;
    int werr_code = -32000;
    int wrc = th_worker_rpc(w, "turn/start", wp, APP_HOST_WORKER_CTRL_TO_MS,
                            &wres, &werr_code, werr, sizeof(werr));
    csilk_json_free(wres);

    if (wrc != 0) {
        th_worker_flush_buffered_notifs(w, false);
        pthread_mutex_lock(&w->state_lock);
        w->state = TH_WORKER_IDLE;
        w->active_turn_id[0] = '\0';
        w->turn_had_error = false;
        pthread_mutex_unlock(&w->state_lock);
        th_worker_release(w);
        th_send_error(h, id_node, werr_code, werr[0] ? werr : "worker rejected turn/start");
        return;
    }

    /* Reply to client BEFORE flushing buffered turn-scoped notifications. */
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "threadId", tid);
    csilk_json_add_string(res, "turnId", turn_id);
    th_send_result(h, id_node, res);

    csilk_json_t* patch = csilk_json_object();
    csilk_json_add_string(patch, "runtime", "running");
    th_emit_thread_updated(h, tid, patch);

    th_worker_flush_buffered_notifs(w, true);
    th_worker_release(w);
}

void
th_handle_turn_steer(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    const char* message = params ? csilk_json_get_string(params, "message") : NULL;
    if (!tid || !tid[0] || !message || !message[0]) {
        th_send_error(h, id_node, -32602, "threadId and message are required");
        return;
    }
    th_worker_t* w = th_worker_find_retain(h, tid);
    if (!w) {
        th_send_error(h, id_node, -32004, "no active worker for thread");
        return;
    }
    csilk_json_t* wp = csilk_json_object();
    csilk_json_add_string(wp, "message", message);
    csilk_json_t* wres = NULL;
    int ecode = -32000;
    char werr[256] = {0};
    int rc = th_worker_rpc(w, "turn/steer", wp, 5000, &wres, &ecode, werr, sizeof(werr));
    csilk_json_free(wres);
    th_worker_release(w);
    if (rc != 0) {
        th_send_error(h, id_node, ecode, werr[0] ? werr : "turn/steer failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

typedef struct {
    th_worker_t* w;
    char         turn_id[64];
} cancel_watch_t;

static void*
cancel_timeout_watcher(void* arg)
{
    cancel_watch_t* cw = (cancel_watch_t*)arg;
    th_worker_t* w = cw->w;
    thread_host_t* h = w->host;
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += APP_HOST_CANCEL_TO_MS / 1000;
    bool timed_out = false;
    pthread_mutex_lock(&w->state_lock);
    while (!w->exited && !w->stopping && strcmp(w->active_turn_id, cw->turn_id) == 0) {
        if (pthread_cond_timedwait(&w->turn_done_cond, &w->state_lock, &deadline) == ETIMEDOUT) {
            timed_out = (!w->exited && !w->stopping && strcmp(w->active_turn_id, cw->turn_id) == 0);
            break;
        }
    }
    pthread_mutex_unlock(&w->state_lock);

    if (timed_out) {
        th_worker_kill_now(w);
        th_worker_stop_detach(h, w->thread_id, 1000);
        csilk_json_t* ep = csilk_json_object();
        csilk_json_add_string(ep, "threadId", w->thread_id);
        csilk_json_add_string(ep, "turnId", cw->turn_id);
        csilk_json_add_string(ep, "code", "worker_timeout");
        csilk_json_add_string(ep, "message", "worker did not stop within cancel timeout");
        th_send_notification(h, "turn/error", ep);
        csilk_json_t* patch = csilk_json_object();
        csilk_json_add_string(patch, "runtime", "error");
        th_emit_thread_updated(h, w->thread_id, patch);
    }
    th_worker_release(w);
    free(cw);
    return NULL;
}

void
th_handle_turn_cancel(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    if (!tid || !tid[0]) {
        th_send_error(h, id_node, -32602, "threadId is required");
        return;
    }
    th_worker_t* w = th_worker_find_retain(h, tid);
    if (!w) {
        th_send_error(h, id_node, -32004, "no active worker for thread");
        return;
    }
    char turn_id[64] = {0};
    pthread_mutex_lock(&w->state_lock);
    snprintf(turn_id, sizeof(turn_id), "%s", w->active_turn_id);
    pthread_mutex_unlock(&w->state_lock);

    csilk_json_t* wres = NULL;
    (void)th_worker_rpc(w, "turn/cancel", csilk_json_object(), 3000, &wres, NULL, NULL, 0);
    csilk_json_free(wres);

    if (turn_id[0]) {
        cancel_watch_t* cw = (cancel_watch_t*)calloc(1, sizeof(*cw));
        if (cw) {
            cw->w = w;
            snprintf(cw->turn_id, sizeof(cw->turn_id), "%s", turn_id);
            pthread_t th;
            if (pthread_create(&th, NULL, cancel_timeout_watcher, cw) == 0) {
                pthread_detach(th);
                w = NULL; /* transferred to watcher */
            } else {
                free(cw);
            }
        }
    }
    if (w) {
        th_worker_release(w);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

static bool
consume_interaction(th_worker_t*       w,
                    th_interact_kind_t kind,
                    const char*        req_id,
                    th_interact_t*     out_copy)
{
    bool found = false;
    bool any_left = false;
    pthread_mutex_lock(&w->state_lock);
    for (int i = 0; i < APP_HOST_MAX_INTERACTIONS; i++) {
        if (w->interactions[i].active && w->interactions[i].kind == kind &&
            strcmp(w->interactions[i].request_id, req_id) == 0) {
            if (out_copy) *out_copy = w->interactions[i];
            w->interactions[i].active = false;
            found = true;
            break;
        }
    }
    for (int i = 0; i < APP_HOST_MAX_INTERACTIONS; i++) {
        if (w->interactions[i].active) { any_left = true; break; }
    }
    if (found && !any_left && (w->state == TH_WORKER_WAITING_APPROVAL || w->state == TH_WORKER_WAITING_INPUT)) {
        w->state = w->active_turn_id[0] ? TH_WORKER_RUNNING : TH_WORKER_IDLE;
    }
    pthread_mutex_unlock(&w->state_lock);
    return found;
}

void
th_handle_approval_respond(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    const char* rid = params ? csilk_json_get_string(params, "request_id") : NULL;
    const char* dec = params ? csilk_json_get_string(params, "decision") : NULL;
    if (!tid || !rid || !dec) {
        th_send_error(h, id_node, -32602, "threadId, request_id, decision are required");
        return;
    }
    th_worker_t* w = th_worker_find_retain(h, tid);
    if (!w || !consume_interaction(w, TH_INTERACT_APPROVAL, rid, NULL)) {
        th_worker_release(w);
        th_send_error(h, id_node, -32004, "approval request not found");
        return;
    }
    csilk_json_t* wp = csilk_json_object();
    csilk_json_add_string(wp, "request_id", rid);
    csilk_json_add_string(wp, "decision", dec);
    const char* fb = csilk_json_get_string(params, "feedback");
    if (fb && fb[0]) csilk_json_add_string(wp, "feedback", fb);
    csilk_json_t* wres = NULL;
    int rc = th_worker_rpc(w, "approval/respond", wp, 5000, &wres, NULL, NULL, 0);
    csilk_json_free(wres);
    th_worker_release(w);
    if (rc != 0) { th_send_error(h, id_node, -32000, "failed to forward approval"); return; }
    csilk_json_t* patch = csilk_json_object();
    csilk_json_add_string(patch, "runtime", "running");
    th_emit_thread_updated(h, tid, patch);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

void
th_handle_input_respond(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    const char* rid = params ? csilk_json_get_string(params, "request_id") : NULL;
    if (!tid || !rid) {
        th_send_error(h, id_node, -32602, "threadId and request_id are required");
        return;
    }
    th_worker_t* w = th_worker_find_retain(h, tid);
    if (!w || !consume_interaction(w, TH_INTERACT_INPUT, rid, NULL)) {
        th_worker_release(w);
        th_send_error(h, id_node, -32004, "input request not found");
        return;
    }
    csilk_json_t* wp = csilk_json_copy((csilk_json_t*)params);
    csilk_json_t* wres = NULL;
    int rc = th_worker_rpc(w, "input/respond", wp, 5000, &wres, NULL, NULL, 0);
    csilk_json_free(wres);
    th_worker_release(w);
    if (rc != 0) { th_send_error(h, id_node, -32000, "failed to forward input response"); return; }
    csilk_json_t* patch = csilk_json_object();
    csilk_json_add_string(patch, "runtime", "running");
    th_emit_thread_updated(h, tid, patch);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

void
th_handle_elicitation_respond(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    const char* rid = params ? csilk_json_get_string(params, "request_id") : NULL;
    const char* action = params ? csilk_json_get_string(params, "action") : NULL;
    if (!tid || !rid || !action) {
        th_send_error(h, id_node, -32602, "threadId, request_id, and action are required");
        return;
    }
    th_worker_t* w = th_worker_find_retain(h, tid);
    th_interact_t inter;
    memset(&inter, 0, sizeof(inter));
    if (!w || !consume_interaction(w, TH_INTERACT_ELICIT, rid, &inter)) {
        th_worker_release(w);
        th_send_error(h, id_node, -32004, "elicitation request not found");
        return;
    }
    csilk_json_t* rbody = csilk_json_object();
    csilk_json_add_string(rbody, "action", action);
    const csilk_json_t* content = csilk_json_get(params, "content");
    if (content) {
        csilk_json_add_object(rbody, "content", csilk_json_copy((csilk_json_t*)content));
    }
    int rc = th_worker_send_response(w, inter.worker_req_is_num, inter.worker_req_num, inter.worker_req_id, rbody);
    th_worker_release(w);
    if (rc != 0) {
        th_send_error(h, id_node, -32000, "failed to send elicitation response to worker");
        return;
    }
    csilk_json_t* patch = csilk_json_object();
    csilk_json_add_string(patch, "runtime", "running");
    th_emit_thread_updated(h, tid, patch);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

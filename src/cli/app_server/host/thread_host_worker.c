#include "cli/app_server/host/thread_host_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/prctl.h>
#endif

static bool
is_turn_scoped_notif(const char* method)
{
    if (!method) {
        return false;
    }
    return strncmp(method, "turn/", 5) == 0 ||
           strncmp(method, "approval/", 9) == 0 ||
           strncmp(method, "input/", 6) == 0 ||
           strncmp(method, "assistant/", 10) == 0 ||
           strncmp(method, "tool/", 5) == 0 ||
           strncmp(method, "plan/", 5) == 0 ||
           strcmp(method, "mcpServer/elicitation/request") == 0;
}

th_worker_t*
th_worker_find_retain(thread_host_t* h, const char* thread_id)
{
    pthread_mutex_lock(&h->lock);
    th_worker_t* found = NULL;
    for (th_worker_t* w = h->workers; w; w = w->next) {
        if (strcmp(w->thread_id, thread_id) == 0) {
            w->ref_count++;
            found = w;
            break;
        }
    }
    pthread_mutex_unlock(&h->lock);
    return found;
}

void
th_worker_release(th_worker_t* w)
{
    if (!w) {
        return;
    }
    thread_host_t* h = w->host;
    bool destroy = false;
    pthread_mutex_lock(&h->lock);
    w->ref_count--;
    if (w->ref_count <= 0) {
        destroy = true;
    }
    pthread_mutex_unlock(&h->lock);
    if (!destroy) {
        return;
    }
    while (w->buf_head) {
        th_notif_node_t* nx = w->buf_head->next;
        free(w->buf_head->method);
        csilk_json_free(w->buf_head->params);
        free(w->buf_head);
        w->buf_head = nx;
    }
    pthread_cond_destroy(&w->turn_done_cond);
    pthread_mutex_destroy(&w->state_lock);
    pthread_mutex_destroy(&w->write_lock);
    free(w);
}

int
th_worker_send_response(th_worker_t*  w,
                        bool          is_num,
                        int64_t       id_num,
                        const char*   id_str,
                        csilk_json_t* result)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    if (is_num) {
        csilk_json_add_int(msg, "id", id_num);
    } else {
        csilk_json_add_string(msg, "id", id_str ? id_str : "");
    }
    csilk_json_add_object(msg, "result", result ? result : csilk_json_object());
    int rc = th_worker_write_json(w, msg);
    csilk_json_free(msg);
    return rc;
}

static void
clear_interactions_locked(th_worker_t* w)
{
    for (int i = 0; i < APP_HOST_MAX_INTERACTIONS; i++) {
        w->interactions[i].active = false;
    }
}

static bool
has_interaction_kind_locked(const th_worker_t* w, th_interact_kind_t k)
{
    for (int i = 0; i < APP_HOST_MAX_INTERACTIONS; i++) {
        if (w->interactions[i].active && w->interactions[i].kind == k) {
            return true;
        }
    }
    return false;
}

static void
record_interaction_locked(th_worker_t*       w,
                          th_interact_kind_t kind,
                          const char*        host_req_id,
                          const char*        worker_req_id,
                          bool               is_num,
                          int64_t            num_id)
{
    for (int i = 0; i < APP_HOST_MAX_INTERACTIONS; i++) {
        if (!w->interactions[i].active) {
            memset(&w->interactions[i], 0, sizeof(w->interactions[i]));
            w->interactions[i].active = true;
            w->interactions[i].kind = kind;
            snprintf(w->interactions[i].request_id, sizeof(w->interactions[i].request_id), "%s", host_req_id);
            snprintf(w->interactions[i].worker_req_id, sizeof(w->interactions[i].worker_req_id), "%s", worker_req_id ? worker_req_id : "");
            w->interactions[i].worker_req_is_num = is_num;
            w->interactions[i].worker_req_num = num_id;
            return;
        }
    }
}

void
th_worker_process_notification(th_worker_t* w, const char* method, csilk_json_t* params)
{
    thread_host_t* h = w->host;
    if (!params || !csilk_json_is_object(params)) {
        csilk_json_free(params);
        params = csilk_json_object();
    }
    csilk_json_replace_object(params, "threadId", csilk_json_string_new(w->thread_id));

    char turn_id_copy[64] = {0};
    bool emit_rt_update = false;
    bool finished_turn = false;
    const char* new_rt = NULL;

    pthread_mutex_lock(&w->state_lock);
    if (w->active_turn_id[0] && is_turn_scoped_notif(method)) {
        snprintf(turn_id_copy, sizeof(turn_id_copy), "%s", w->active_turn_id);
        csilk_json_replace_object(params, "turnId", csilk_json_string_new(turn_id_copy));
    }
    w->last_active_ms = th_now_ms();

    if (strcmp(method, "approval/request") == 0) {
        const char* rid = csilk_json_get_string(params, "request_id");
        if (rid && rid[0]) {
            record_interaction_locked(w, TH_INTERACT_APPROVAL, rid, rid, false, 0);
        }
        w->state = TH_WORKER_WAITING_APPROVAL;
        new_rt = "waiting-approval";
        emit_rt_update = true;
    } else if (strcmp(method, "input/request") == 0) {
        const char* rid = csilk_json_get_string(params, "request_id");
        if (rid && rid[0]) {
            record_interaction_locked(w, TH_INTERACT_INPUT, rid, rid, false, 0);
        }
        w->state = TH_WORKER_WAITING_INPUT;
        new_rt = "waiting-input";
        emit_rt_update = true;
    } else if (strcmp(method, "mcpServer/elicitation/request") == 0) {
        w->state = TH_WORKER_WAITING_INPUT;
        new_rt = "waiting-input";
        emit_rt_update = true;
    } else if (strcmp(method, "turn/error") == 0) {
        /* Non-fatal error does NOT terminate the turn slot; wait for turn/done. */
        w->turn_had_error = true;
    } else if (strcmp(method, "turn/done") == 0) {
        bool had_err = w->turn_had_error;
        w->turn_had_error = false;
        w->last_turn_error = had_err;
        w->active_turn_id[0] = '\0';
        clear_interactions_locked(w);
        w->state = TH_WORKER_IDLE;
        new_rt = had_err ? "error" : "idle";
        emit_rt_update = true;
        finished_turn = true;
        pthread_cond_broadcast(&w->turn_done_cond);
    }
    pthread_mutex_unlock(&w->state_lock);

    th_send_notification(h, method, params);
    if (finished_turn) {
        pthread_mutex_lock(&h->lock);
        th_invalidate_session_cache_locked(h, w->thread_id);
        pthread_mutex_unlock(&h->lock);
        th_scheduler_on_turn_done(h, w->thread_id, w->last_turn_error);
    }
    if (emit_rt_update && new_rt) {
        csilk_json_t* patch = csilk_json_object();
        csilk_json_add_string(patch, "runtime", new_rt);
        if (finished_turn) {
            csilk_json_add_int(patch, "updatedAt", (int64_t)time(NULL));
        }
        th_emit_thread_updated(h, w->thread_id, patch);
    }
}

void
th_worker_flush_buffered_notifs(th_worker_t* w, bool emit)
{
    pthread_mutex_lock(&w->state_lock);
    th_notif_node_t* head = w->buf_head;
    w->buf_head = NULL;
    w->buf_tail = NULL;
    w->turn_start_pending = false;
    pthread_mutex_unlock(&w->state_lock);

    while (head) {
        th_notif_node_t* nx = head->next;
        if (emit && head->method) {
            th_worker_process_notification(w, head->method, head->params);
        } else {
            csilk_json_free(head->params);
        }
        free(head->method);
        free(head);
        head = nx;
    }
}

static void
handle_worker_server_request(th_worker_t* w, const csilk_json_t* msg, const char* method)
{
    const csilk_json_t* wid_node = csilk_json_get(msg, "id");
    bool is_num = (wid_node && csilk_json_is_number(wid_node));
    int64_t num_id = is_num ? csilk_json_as_int64(wid_node, 0) : 0;
    const char* str_id = (wid_node && csilk_json_is_string(wid_node)) ? csilk_json_string_value(wid_node) : "";

    if (strcmp(method, "mcpServer/elicitation/request") != 0) {
        return;
    }
    thread_host_t* h = w->host;
    pthread_mutex_lock(&h->lock);
    h->elicit_seq++;
    unsigned seq = h->elicit_seq;
    pthread_mutex_unlock(&h->lock);

    char host_rid[96];
    snprintf(host_rid, sizeof(host_rid), "elicit_%s_%u", w->thread_id, seq);

    const csilk_json_t* rp = csilk_json_get(msg, "params");
    csilk_json_t* p = (rp && csilk_json_is_object(rp)) ? csilk_json_copy((csilk_json_t*)rp) : csilk_json_object();
    csilk_json_replace_object(p, "request_id", csilk_json_string_new(host_rid));
    csilk_json_replace_object(p, "threadId", csilk_json_string_new(w->thread_id));

    pthread_mutex_lock(&w->state_lock);
    if (w->active_turn_id[0]) {
        csilk_json_replace_object(p, "turnId", csilk_json_string_new(w->active_turn_id));
    }
    record_interaction_locked(w, TH_INTERACT_ELICIT, host_rid, str_id, is_num, num_id);
    w->state = TH_WORKER_WAITING_INPUT;
    w->last_active_ms = th_now_ms();
    bool buf = w->turn_start_pending;
    if (buf) {
        th_notif_node_t* node = (th_notif_node_t*)calloc(1, sizeof(*node));
        if (node) {
            node->method = strdup(method);
            node->params = p;
            if (w->buf_tail) w->buf_tail->next = node; else w->buf_head = node;
            w->buf_tail = node;
            p = NULL;
        }
    }
    pthread_mutex_unlock(&w->state_lock);

    if (!buf && p) {
        th_send_notification(h, method, p);
        csilk_json_t* patch = csilk_json_object();
        csilk_json_add_string(patch, "runtime", "waiting-input");
        th_emit_thread_updated(h, w->thread_id, patch);
    } else if (p) {
        csilk_json_free(p);
    }
    (void)has_interaction_kind_locked;
}

void*
th_worker_reader_main(void* arg)
{
    th_worker_t* w = (th_worker_t*)arg;
    thread_host_t* h = w->host;
    FILE* fp = fdopen(w->stdout_fd, "r");
    w->stdout_fd = -1;
    char* line = NULL;
    size_t cap = 0;

    while (fp && getline(&line, &cap, fp) >= 0) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0) {
            continue;
        }
        csilk_json_t* msg = csilk_json_parse(line);
        if (!msg || !csilk_json_is_object(msg)) {
            csilk_json_free(msg);
            continue;
        }
        const char* method = csilk_json_get_string(msg, "method");
        const csilk_json_t* id_node = csilk_json_get(msg, "id");

        if (method && method[0] && id_node && !csilk_json_is_null(id_node)) {
            handle_worker_server_request(w, msg, method);
        } else if (method && method[0]) {
            const csilk_json_t* pnode = csilk_json_get(msg, "params");
            csilk_json_t* pcopy = (pnode && csilk_json_is_object(pnode))
                                      ? csilk_json_copy((csilk_json_t*)pnode)
                                      : csilk_json_object();
            bool should_buf = false;
            pthread_mutex_lock(&w->state_lock);
            if (w->turn_start_pending && is_turn_scoped_notif(method)) {
                th_notif_node_t* node = (th_notif_node_t*)calloc(1, sizeof(*node));
                if (node) {
                    node->method = strdup(method);
                    node->params = pcopy;
                    if (w->buf_tail) w->buf_tail->next = node; else w->buf_head = node;
                    w->buf_tail = node;
                    pcopy = NULL;
                    should_buf = true;
                }
            }
            pthread_mutex_unlock(&w->state_lock);
            if (!should_buf) {
                th_worker_process_notification(w, method, pcopy);
            }
        } else if (id_node && csilk_json_is_number(id_node)) {
            uint64_t rid = (uint64_t)csilk_json_as_int64(id_node, 0);
            th_pending_rpc_t* found = NULL;
            pthread_mutex_lock(&w->state_lock);
            for (th_pending_rpc_t** pp = &w->pending_rpcs; *pp; pp = &(*pp)->next) {
                if ((*pp)->id == rid) {
                    found = *pp;
                    *pp = found->next;
                    found->next = NULL;
                    break;
                }
            }
            pthread_mutex_unlock(&w->state_lock);
            if (found) {
                pthread_mutex_lock(&found->lock);
                const csilk_json_t* err = csilk_json_get_object(msg, "error");
                if (err) {
                    found->is_error = true;
                    found->err_code = (int)csilk_json_as_int64(csilk_json_get(err, "code"), -32000);
                    const char* em = csilk_json_get_string(err, "message");
                    snprintf(found->err_msg, sizeof(found->err_msg), "%s", em ? em : "worker RPC error");
                } else {
                    const csilk_json_t* rn = csilk_json_get(msg, "result");
                    found->result = rn ? csilk_json_copy((csilk_json_t*)rn) : csilk_json_object();
                }
                found->done = true;
                pthread_cond_signal(&found->cond);
                pthread_mutex_unlock(&found->lock);
            }
        }
        csilk_json_free(msg);
    }

    free(line);
    if (fp) {
        fclose(fp);
    }

    char exited_turn_id[64] = {0};
    bool was_stopping = false;
    th_pending_rpc_t* stale = NULL;
    pthread_mutex_lock(&w->state_lock);
    w->exited = true;
    was_stopping = w->stopping;
    stale = w->pending_rpcs;
    w->pending_rpcs = NULL;
    if (w->active_turn_id[0]) {
        snprintf(exited_turn_id, sizeof(exited_turn_id), "%s", w->active_turn_id);
        w->active_turn_id[0] = '\0';
    }
    clear_interactions_locked(w);
    w->turn_had_error = false;
    if (!was_stopping && exited_turn_id[0]) {
        w->last_turn_error = true;
    }
    w->state = TH_WORKER_STOPPING;
    pthread_cond_broadcast(&w->turn_done_cond);
    pthread_mutex_unlock(&w->state_lock);

    while (stale) {
        th_pending_rpc_t* nx = stale->next;
        pthread_mutex_lock(&stale->lock);
        stale->is_error = true;
        stale->err_code = -32000;
        snprintf(stale->err_msg, sizeof(stale->err_msg), "worker exited");
        stale->done = true;
        pthread_cond_signal(&stale->cond);
        pthread_mutex_unlock(&stale->lock);
        stale = nx;
    }

    if (!was_stopping && exited_turn_id[0]) {
        csilk_json_t* ep = csilk_json_object();
        csilk_json_add_string(ep, "threadId", w->thread_id);
        csilk_json_add_string(ep, "turnId", exited_turn_id);
        csilk_json_add_string(ep, "code", "worker_exited");
        csilk_json_add_string(ep, "message", "worker process exited unexpectedly");
        th_send_notification(h, "turn/error", ep);
        csilk_json_t* patch = csilk_json_object();
        csilk_json_add_string(patch, "runtime", "error");
        th_emit_thread_updated(h, w->thread_id, patch);
    }

    /* Teardown ownership: exactly one party releases the registry
     * reference, reaps the child and detaches this thread. The
     * h->lock-protected unlink below is the claim: if a concurrent
     * th_worker_stop_detach/stop_all already unlinked us, the stop path
     * owns teardown (it joins this thread), so we must NOT detach, reap
     * or release here — doing so raced a pthread_join against
     * pthread_detach and triple-released a two-reference worker
     * (ref_count underflow -> double free). */
    if (!was_stopping) {
        pthread_mutex_lock(&w->write_lock);
        if (w->stdin_fd >= 0) {
            close(w->stdin_fd);
            w->stdin_fd = -1;
        }
        pthread_mutex_unlock(&w->write_lock);
        bool owner = false;
        pthread_mutex_lock(&h->lock);
        for (th_worker_t** pp = &h->workers; *pp; pp = &(*pp)->next) {
            if (*pp == w) {
                *pp = w->next;
                w->next = NULL;
                owner = true;
                break;
            }
        }
        pthread_mutex_unlock(&h->lock);
        if (owner) {
            if (w->pid > 0) {
                int st = 0;
                (void)waitpid(w->pid, &st, 0);
                w->pid = -1;
            }
            w->reader_started = false;
            pthread_detach(pthread_self());
            th_worker_release(w);
        }
    }
    return NULL;
}



#include "cli/app_server/host/thread_host_priv.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int
write_all_fd(int fd, const char* data, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

int
th_worker_write_json(th_worker_t* w, csilk_json_t* msg)
{
    size_t len = 0;
    char* s = csilk_json_serialize(msg, &len);
    if (!s) return -1;
    pthread_mutex_lock(&w->write_lock);
    int rc = -1;
    if (w->stdin_fd >= 0) {
        rc = write_all_fd(w->stdin_fd, s, len);
        if (rc == 0) rc = write_all_fd(w->stdin_fd, "\n", 1);
    }
    pthread_mutex_unlock(&w->write_lock);
    free(s);
    return rc;
}

int
th_worker_rpc(th_worker_t*   w,
              const char*    method,
              csilk_json_t*  params,
              int            timeout_ms,
              csilk_json_t** out_result,
              int*           out_err_code,
              char*          err_buf,
              size_t         err_cap)
{
    if (out_result) *out_result = NULL;
    if (out_err_code) *out_err_code = -32000;
    if (!w || !method) {
        csilk_json_free(params);
        return -1;
    }
    th_pending_rpc_t req;
    memset(&req, 0, sizeof(req));
    pthread_mutex_init(&req.lock, NULL);
    pthread_cond_init(&req.cond, NULL);

    pthread_mutex_lock(&w->state_lock);
    if (w->exited || w->stopping) {
        pthread_mutex_unlock(&w->state_lock);
        pthread_cond_destroy(&req.cond);
        pthread_mutex_destroy(&req.lock);
        csilk_json_free(params);
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "worker is stopped");
        return -1;
    }
    w->next_rpc_id++;
    req.id = w->next_rpc_id;
    req.next = w->pending_rpcs;
    w->pending_rpcs = &req;
    w->last_active_ms = th_now_ms();
    pthread_mutex_unlock(&w->state_lock);

    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    csilk_json_add_int(msg, "id", (int64_t)req.id);
    csilk_json_add_string(msg, "method", method);
    csilk_json_add_object(msg, "params", params ? params : csilk_json_object());
    int wrc = th_worker_write_json(w, msg);
    csilk_json_free(msg);

    if (wrc != 0) {
        pthread_mutex_lock(&w->state_lock);
        for (th_pending_rpc_t** pp = &w->pending_rpcs; *pp; pp = &(*pp)->next) {
            if (*pp == &req) { *pp = req.next; break; }
        }
        pthread_mutex_unlock(&w->state_lock);
        pthread_cond_destroy(&req.cond);
        pthread_mutex_destroy(&req.lock);
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "failed to write to worker");
        return -1;
    }

    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    bool timed_out = false;
    pthread_mutex_lock(&req.lock);
    while (!req.done) {
        if (pthread_cond_timedwait(&req.cond, &req.lock, &deadline) == ETIMEDOUT) {
            timed_out = !req.done;
            break;
        }
    }
    pthread_mutex_unlock(&req.lock);

    if (timed_out) {
        pthread_mutex_lock(&w->state_lock);
        for (th_pending_rpc_t** pp = &w->pending_rpcs; *pp; pp = &(*pp)->next) {
            if (*pp == &req) { *pp = req.next; break; }
        }
        pthread_mutex_unlock(&w->state_lock);
        csilk_json_free(req.result);
        pthread_cond_destroy(&req.cond);
        pthread_mutex_destroy(&req.lock);
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "worker RPC '%s' timed out", method);
        return -1;
    }

    int rc = req.is_error ? -1 : 0;
    if (req.is_error) {
        if (out_err_code) *out_err_code = req.err_code;
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "%s", req.err_msg);
        csilk_json_free(req.result);
    } else if (out_result) {
        *out_result = req.result;
    } else {
        csilk_json_free(req.result);
    }
    pthread_cond_destroy(&req.cond);
    pthread_mutex_destroy(&req.lock);
    return rc;
}

static void
stop_worker_object(th_worker_t* w, int timeout_ms)
{
    pthread_mutex_lock(&w->state_lock);
    w->stopping = true;
    w->state = TH_WORKER_STOPPING;
    pthread_mutex_unlock(&w->state_lock);

    csilk_json_t* sd = csilk_json_object();
    csilk_json_add_string(sd, "jsonrpc", "2.0");
    csilk_json_add_int(sd, "id", 0);
    csilk_json_add_string(sd, "method", "shutdown");
    csilk_json_add_object(sd, "params", csilk_json_object());
    (void)th_worker_write_json(w, sd);
    csilk_json_free(sd);

    pthread_mutex_lock(&w->write_lock);
    if (w->stdin_fd >= 0) {
        close(w->stdin_fd);
        w->stdin_fd = -1;
    }
    pthread_mutex_unlock(&w->write_lock);

    if (w->pid > 0) {
        int64_t deadline = th_now_ms() + timeout_ms;
        bool exited = false;
        while (th_now_ms() < deadline) {
            int st = 0;
            pid_t r = waitpid(w->pid, &st, WNOHANG);
            if (r == w->pid || r < 0) {
                exited = true;
                break;
            }
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 25000000L};
            nanosleep(&ts, NULL);
        }
        if (!exited) {
            (void)kill(w->pid, SIGKILL);
            int st = 0;
            (void)waitpid(w->pid, &st, 0);
        }
        w->pid = -1;
    }
    if (w->reader_started) {
        (void)pthread_join(w->reader_thread, NULL);
        w->reader_started = false;
    }
    if (w->stdout_fd >= 0) {
        close(w->stdout_fd);
        w->stdout_fd = -1;
    }
}

void
th_worker_kill_now(th_worker_t* w)
{
    if (!w) return;
    pthread_mutex_lock(&w->write_lock);
    if (w->stdin_fd >= 0) {
        close(w->stdin_fd);
        w->stdin_fd = -1;
    }
    pthread_mutex_unlock(&w->write_lock);
    if (w->pid > 0) {
        (void)kill(w->pid, SIGKILL);
    }
}

void
th_worker_stop_detach(thread_host_t* h, const char* thread_id, int timeout_ms)
{
    th_worker_t* target = NULL;
    pthread_mutex_lock(&h->lock);
    for (th_worker_t** pp = &h->workers; *pp; pp = &(*pp)->next) {
        if (strcmp((*pp)->thread_id, thread_id) == 0) {
            target = *pp;
            *pp = target->next;
            target->next = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&h->lock);
    if (!target) return;
    stop_worker_object(target, timeout_ms);
    th_worker_release(target);
}

void
th_worker_stop_all(thread_host_t* h, int timeout_ms)
{
    for (;;) {
        pthread_mutex_lock(&h->lock);
        th_worker_t* w = h->workers;
        if (w) {
            h->workers = w->next;
            w->next = NULL;
        }
        pthread_mutex_unlock(&h->lock);
        if (!w) break;
        stop_worker_object(w, timeout_ms);
        th_worker_release(w);
    }
}

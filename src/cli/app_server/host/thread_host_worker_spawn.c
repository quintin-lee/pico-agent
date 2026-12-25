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

static void
worker_spawn_exec(thread_host_t*       h,
                  const char*          cwd,
                  ai_sandbox_mode_t    eff_sb,
                  ai_approval_policy_t eff_ap,
                  int                  in_pipe[2],
                  int                  out_pipe[2],
                  pid_t                parent_pid)
{
#ifdef __linux__
    (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() != parent_pid) {
        _exit(1);
    }
#else
    (void)parent_pid;
#endif
    (void)dup2(in_pipe[0], STDIN_FILENO);
    (void)dup2(out_pipe[1], STDOUT_FILENO);
    close(in_pipe[0]);
    close(in_pipe[1]);
    close(out_pipe[0]);
    close(out_pipe[1]);

    int nargv = 0;
    const char* argv[18];
    argv[nargv++] = h->self_bin;
    argv[nargv++] = "app-server";
    argv[nargv++] = "--cwd";
    argv[nargv++] = cwd;
    argv[nargv++] = "--sandbox";
    argv[nargv++] = ai_sandbox_mode_to_string(eff_sb);
    argv[nargv++] = "--approval";
    argv[nargv++] = ai_approval_policy_to_string(eff_ap);
    argv[nargv++] = "--stdio";
    if (h->opts.profile && h->opts.profile[0]) {
        argv[nargv++] = "--profile";
        argv[nargv++] = h->opts.profile;
    }
    if (h->opts.config_path && h->opts.config_path[0]) {
        argv[nargv++] = "--config";
        argv[nargv++] = h->opts.config_path;
    }
    if (h->opts.strict_config) argv[nargv++] = "--strict-config";
    if (h->opts.ignore_user_config) argv[nargv++] = "--ignore-user-config";
    if (h->opts.ignore_rules) argv[nargv++] = "--ignore-rules";
    argv[nargv] = NULL;
    execv(h->self_bin, (char* const*)argv);
    _exit(127);
}

int
th_worker_ensure(thread_host_t* h,
                 const char*    thread_id,
                 const char*    cwd,
                 th_worker_t**  out_worker,
                 char*          err_buf,
                 size_t         err_cap)
{
    th_worker_t* existing = th_worker_find_retain(h, thread_id);
    if (existing) {
        pthread_mutex_lock(&existing->state_lock);
        bool dead = existing->exited || existing->stopping;
        pthread_mutex_unlock(&existing->state_lock);
        if (!dead) {
            *out_worker = existing;
            return 0;
        }
        th_worker_release(existing);
    }

    bool has_cat_sb = false, has_cat_ap = false;
    ai_sandbox_mode_t cat_sb = AI_SANDBOX_WORKSPACE_WRITE;
    ai_approval_policy_t cat_ap = AI_APPROVAL_ON_REQUEST;
    pthread_mutex_lock(&h->lock);
    th_entry_t* e = th_find_entry_locked(h, thread_id);
    if (e) {
        has_cat_sb = e->has_sandbox;
        cat_sb = e->sandbox;
        has_cat_ap = e->has_approval;
        cat_ap = e->approval;
    }
    pthread_mutex_unlock(&h->lock);

    ai_sandbox_mode_t eff_sb = AI_SANDBOX_WORKSPACE_WRITE;
    ai_approval_policy_t eff_ap = AI_APPROVAL_ON_REQUEST;
    bool clamped = false;
    char wbuf[256] = {0};
    th_resolve_effective_policy(h, cwd, has_cat_sb, cat_sb, has_cat_ap, cat_ap,
                                &eff_sb, &eff_ap, &clamped, wbuf, sizeof(wbuf));
    if (clamped && wbuf[0]) {
        char wm[384];
        snprintf(wm, sizeof(wm), "thread %s: %s", thread_id, wbuf);
        pthread_mutex_lock(&h->lock);
        th_add_warning(h, wm);
        pthread_mutex_unlock(&h->lock);
    }

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
        if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
        if (out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "failed to create worker pipes");
        return -1;
    }
    pid_t parent_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "fork failed");
        return -1;
    }
    if (pid == 0) {
        worker_spawn_exec(h, cwd, eff_sb, eff_ap, in_pipe, out_pipe, parent_pid);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);

    th_worker_t* w = (th_worker_t*)calloc(1, sizeof(*w));
    if (!w) {
        close(in_pipe[1]); close(out_pipe[0]);
        (void)kill(pid, SIGKILL);
        int st = 0;
        (void)waitpid(pid, &st, 0);
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "out of memory");
        return -1;
    }
    w->host = h;
    snprintf(w->thread_id, sizeof(w->thread_id), "%s", thread_id);
    snprintf(w->cwd, sizeof(w->cwd), "%s", cwd);
    w->sandbox = eff_sb;
    w->approval = eff_ap;
    w->pid = pid;
    w->stdin_fd = in_pipe[1];
    w->stdout_fd = out_pipe[0];
    w->state = TH_WORKER_STARTING;
    w->last_active_ms = th_now_ms();
    w->ref_count = 2;
    pthread_mutex_init(&w->write_lock, NULL);
    pthread_mutex_init(&w->state_lock, NULL);
    pthread_cond_init(&w->turn_done_cond, NULL);

    if (pthread_create(&w->reader_thread, NULL, th_worker_reader_main, w) != 0) {
        close(w->stdin_fd); close(w->stdout_fd);
        (void)kill(pid, SIGKILL);
        int st = 0;
        (void)waitpid(pid, &st, 0);
        pthread_cond_destroy(&w->turn_done_cond);
        pthread_mutex_destroy(&w->state_lock);
        pthread_mutex_destroy(&w->write_lock);
        free(w);
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "failed to create worker reader thread");
        return -1;
    }
    w->reader_started = true;

    pthread_mutex_lock(&h->lock);
    w->next = h->workers;
    h->workers = w;
    pthread_mutex_unlock(&h->lock);

    csilk_json_t* init_res = NULL;
    int irc = th_worker_rpc(w, "initialize", csilk_json_object(), APP_HOST_WORKER_CTRL_TO_MS,
                            &init_res, NULL, err_buf, err_cap);
    csilk_json_free(init_res);
    if (irc != 0) {
        th_worker_stop_detach(h, thread_id, 1000);
        th_worker_release(w);
        return -1;
    }

    csilk_json_t* rp = csilk_json_object();
    csilk_json_add_string(rp, "session_id", thread_id);
    csilk_json_t* res_out = NULL;
    int rrc = th_worker_rpc(w, "session/resume", rp, APP_HOST_WORKER_CTRL_TO_MS,
                            &res_out, NULL, err_buf, err_cap);
    if (rrc == 0 && res_out && csilk_json_is_object(res_out)) {
        pthread_mutex_lock(&w->state_lock);
        w->context_tokens = (int)csilk_json_as_int64(csilk_json_get(res_out, "context_tokens"), 0);
        w->context_window = (int)csilk_json_as_int64(csilk_json_get(res_out, "context_window"), 0);
        w->context_pct = (int)csilk_json_as_int64(csilk_json_get(res_out, "context_pct"), 0);
        w->compact_count = (int)csilk_json_as_int64(csilk_json_get(res_out, "compact_count"), 0);
        w->has_context_stats = (csilk_json_get(res_out, "context_window") != NULL);
        pthread_mutex_unlock(&w->state_lock);
    }
    csilk_json_free(res_out);
    if (rrc != 0) {
        th_worker_stop_detach(h, thread_id, 1000);
        th_worker_release(w);
        return -1;
    }

    pthread_mutex_lock(&w->state_lock);
    w->state = TH_WORKER_IDLE;
    w->last_active_ms = th_now_ms();
    pthread_mutex_unlock(&w->state_lock);
    *out_worker = w;
    return 0;
}

void*
th_idle_eviction_main(void* arg)
{
    thread_host_t* h = (thread_host_t*)arg;
    int64_t sleep_ms = h->idle_timeout_ms / 4;
    if (sleep_ms > 500) sleep_ms = 500;
    if (sleep_ms < 50) sleep_ms = 50;

    for (;;) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += sleep_ms / 1000;
        deadline.tv_nsec += (long)(sleep_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock(&h->lock);
        if (!h->shutdown_requested) {
            (void)pthread_cond_timedwait(&h->idle_cond, &h->lock, &deadline);
        }
        if (h->shutdown_requested) {
            pthread_mutex_unlock(&h->lock);
            break;
        }
        int64_t now = th_now_ms();
        char* evict_id = NULL;
        for (th_worker_t* w = h->workers; w; w = w->next) {
            pthread_mutex_lock(&w->state_lock);
            bool has_int = false;
            for (int i = 0; i < APP_HOST_MAX_INTERACTIONS; i++) {
                if (w->interactions[i].active) { has_int = true; break; }
            }
            bool idle_old = (w->state == TH_WORKER_IDLE &&
                             w->inflight_ctrl_ops == 0 &&
                             !has_int &&
                             !w->turn_start_pending &&
                             (now - w->last_active_ms) >= h->idle_timeout_ms);
            pthread_mutex_unlock(&w->state_lock);
            if (idle_old) {
                evict_id = strdup(w->thread_id);
                break;
            }
        }
        pthread_mutex_unlock(&h->lock);
        if (evict_id) {
            th_worker_stop_detach(h, evict_id, APP_HOST_WORKER_STOP_TO_MS);
            free(evict_id);
        }
    }
    return NULL;
}

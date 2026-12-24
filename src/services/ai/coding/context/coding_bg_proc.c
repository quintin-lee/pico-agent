#include "services/ai/coding/context/coding_bg_proc_priv.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BG_MAX_PROCS     32
#define BG_BUF_CAP       (128 * 1024)
#define BG_WAIT_DEFAULT  500
#define BG_WAIT_MAX      60000
#define BG_IDLE_YIELD_MS 50

typedef struct {
    bool    used;
    bool    running;
    bool    is_pty;
    char    proc_id[32];
    int     session_id;
    pid_t   pid;
    int     in_fd;
    int     out_fd;
    char    command[256];
    char    cwd[PATH_MAX];
    int     exit_code;
    int64_t started_at;
    char*   buf;
    size_t  buf_len;
    size_t  read_cursor;
    size_t  total_output_bytes;
} bg_slot_t;

static pthread_mutex_t s_bg_lock = PTHREAD_MUTEX_INITIALIZER;
static bg_slot_t       s_slots[BG_MAX_PROCS];
static unsigned        s_seq = 0;


static int64_t
mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}


static void
slot_append_locked(bg_slot_t* s, const char* data, size_t len)
{
    if (!s || !s->buf || !data || len == 0) {
        return;
    }
    s->total_output_bytes += len;
    if (len >= BG_BUF_CAP) {
        data += (len - BG_BUF_CAP);
        len = BG_BUF_CAP;
        s->buf_len = 0;
        s->read_cursor = 0;
    } else if (s->buf_len + len > BG_BUF_CAP) {
        size_t drop = (s->buf_len + len) - BG_BUF_CAP;
        if (drop >= s->buf_len) {
            s->buf_len = 0;
            s->read_cursor = 0;
        } else {
            memmove(s->buf, s->buf + drop, s->buf_len - drop);
            s->buf_len -= drop;
            s->read_cursor = (s->read_cursor > drop) ? (s->read_cursor - drop) : 0;
        }
    }
    memcpy(s->buf + s->buf_len, data, len);
    s->buf_len += len;
}

static void
slot_drain_locked(bg_slot_t* s)
{
    if (!s || s->out_fd < 0) {
        return;
    }
    char tmp[4096];
    for (;;) {
        ssize_t n = read(s->out_fd, tmp, sizeof(tmp));
        if (n > 0 && (size_t)n <= sizeof(tmp)) {
            slot_append_locked(s, tmp, (size_t)n);
        } else if (n == 0) {
            if (s->out_fd != s->in_fd) {
                close(s->out_fd);
            }
            s->out_fd = -1;
            break;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EIO && s->is_pty) {
                /* Linux PTY returns EIO once the slave side closes */
                if (s->out_fd != s->in_fd) {
                    close(s->out_fd);
                }
                s->out_fd = -1;
                break;
            }
            if (s->out_fd != s->in_fd) {
                close(s->out_fd);
            }
            s->out_fd = -1;
            break;
        }
    }
}

static void
slot_reap_locked(bg_slot_t* s)
{
    if (!s || !s->running || s->pid <= 0) {
        return;
    }
    int   st = 0;
    pid_t w = waitpid(s->pid, &st, WNOHANG);
    if (w == s->pid) {
        s->running = false;
        if (WIFEXITED(st)) {
            s->exit_code = WEXITSTATUS(st);
        } else if (WIFSIGNALED(st)) {
            s->exit_code = 128 + WTERMSIG(st);
        } else {
            s->exit_code = -1;
        }
        if (s->in_fd >= 0) {
            if (s->in_fd != s->out_fd) {
                close(s->in_fd);
            }
            s->in_fd = -1;
        }
    }
}

static char*
slot_consume_locked(bg_slot_t* s)
{
    if (!s || !s->buf || s->read_cursor >= s->buf_len) {
        return strdup("");
    }
    size_t n = s->buf_len - s->read_cursor;
    char*  out = (char*)malloc(n + 1);
    if (!out) {
        return strdup("");
    }
    memcpy(out, s->buf + s->read_cursor, n);
    out[n] = '\0';
    s->read_cursor = s->buf_len;
    return out;
}

static bg_slot_t*
find_slot_locked(const char* proc_id)
{
    if (!proc_id || !proc_id[0]) {
        return NULL;
    }
    char* endp = NULL;
    long  num_id = strtol(proc_id, &endp, 10);
    bool  is_numeric = (endp && endp != proc_id && *endp == '\0' && num_id > 0);
    for (size_t i = 0; i < BG_MAX_PROCS; i++) {
        if (!s_slots[i].used) {
            continue;
        }
        if (strcmp(s_slots[i].proc_id, proc_id) == 0) {
            return &s_slots[i];
        }
        if (is_numeric && s_slots[i].session_id == (int)num_id) {
            return &s_slots[i];
        }
    }
    return NULL;
}

int
coding_bg_proc_get_session_id(const char* proc_id)
{
    pthread_mutex_lock(&s_bg_lock);
    bg_slot_t* s = find_slot_locked(proc_id);
    int        sid = s ? s->session_id : -1;
    pthread_mutex_unlock(&s_bg_lock);
    return sid;
}

static void
slot_free_locked(bg_slot_t* s)
{
    if (s->out_fd >= 0 && s->out_fd != s->in_fd) {
        close(s->out_fd);
    }
    if (s->in_fd >= 0) {
        close(s->in_fd);
    }
    s->in_fd = -1;
    s->out_fd = -1;
    free(s->buf);
    memset(s, 0, sizeof(*s));
    s->in_fd = -1;
    s->out_fd = -1;
}

static bool
is_allowed_shell_path(const char* shell)
{
    if (!shell || !shell[0]) {
        return false;
    }
    if (strcmp(shell, "/bin/sh") == 0 || strcmp(shell, "/bin/bash") == 0 ||
        strcmp(shell, "/usr/bin/bash") == 0 || strcmp(shell, "/bin/zsh") == 0 ||
        strcmp(shell, "/usr/bin/zsh") == 0 || strcmp(shell, "/bin/dash") == 0 ||
        strcmp(shell, "/usr/bin/sh") == 0) {
        return access(shell, X_OK) == 0;
    }
    return false;
}

int
coding_bg_proc_start_unified(const char*                   workspace_root,
                             const char* const*            extra_dirs,
                             size_t                        extra_cnt,
                             const char*                   cwd,
                             const char*                   command,
                             ai_sandbox_mode_t             sandbox_mode,
                             bool                          allow_network,
                             const coding_bg_start_opts_t* opts,
                             char*                         out_proc_id,
                             size_t                        id_cap,
                             int*                          out_session_id,
                             char**                        out_initial_output,
                             bool*                         out_running,
                             int*                          out_exit_code,
                             bool*                         out_truncated,
                             char*                         err_buf,
                             size_t                        err_cap)
{
    if (out_initial_output) {
        *out_initial_output = NULL;
    }
    if (out_running) {
        *out_running = false;
    }
    if (out_exit_code) {
        *out_exit_code = -1;
    }
    if (out_session_id) {
        *out_session_id = -1;
    }
    if (out_truncated) {
        *out_truncated = false;
    }
    if (!command || !command[0]) {
        coding_bg_proc_set_err(err_buf, err_cap, "command is required");
        return -1;
    }

    bool   use_pty = opts ? opts->use_pty : false;
    int    pty_cols = (opts && opts->pty_cols > 0) ? opts->pty_cols : 120;
    int    pty_rows = (opts && opts->pty_rows > 0) ? opts->pty_rows : 24;
    int    wait_ms = opts ? opts->wait_ms : BG_WAIT_DEFAULT;
    bool   auto_reap = opts ? opts->auto_reap_on_exit : false;
    bool   yield_idle = opts ? opts->yield_until_idle : false;
    size_t max_out = opts ? opts->max_output_bytes : 0;

    coding_bg_spawn_plan_t* plan = (coding_bg_spawn_plan_t*)calloc(1, sizeof(*plan));
    if (!plan) {
        coding_bg_proc_set_err(err_buf, err_cap, "out of memory");
        return -1;
    }
    if (coding_bg_proc_spawn_prepare(workspace_root,
                                     extra_dirs,
                                     extra_cnt,
                                     cwd,
                                     sandbox_mode,
                                     allow_network,
                                     use_pty,
                                     pty_cols,
                                     pty_rows,
                                     plan,
                                     err_buf,
                                     err_cap) != 0) {
        free(plan);
        return -1;
    }
    if (opts && opts->shell && opts->shell[0] && is_allowed_shell_path(opts->shell)) {
        snprintf(plan->shell_path, sizeof(plan->shell_path), "%s", opts->shell);
    }
    plan->login_shell = opts ? opts->login : false;

    pthread_mutex_lock(&s_bg_lock);
    int slot_idx = -1;
    for (int i = 0; i < BG_MAX_PROCS; i++) {
        if (s_slots[i].used && s_slots[i].running) {
            slot_drain_locked(&s_slots[i]);
            slot_reap_locked(&s_slots[i]);
        }
        if (!s_slots[i].used && slot_idx < 0) {
            slot_idx = i;
        }
    }
    if (slot_idx < 0) {
        /* Recycle an exited slot if all slots are occupied */
        for (int i = 0; i < BG_MAX_PROCS; i++) {
            if (!s_slots[i].running) {
                slot_free_locked(&s_slots[i]);
                slot_idx = i;
                break;
            }
        }
    }
    if (slot_idx < 0) {
        pthread_mutex_unlock(&s_bg_lock);
        free(plan);
        coding_bg_proc_set_err(err_buf, err_cap, "max background processes reached (32)");
        return -1;
    }

    char* buf = (char*)calloc(BG_BUF_CAP, 1);
    if (!buf) {
        pthread_mutex_unlock(&s_bg_lock);
        free(plan);
        coding_bg_proc_set_err(err_buf, err_cap, "out of memory");
        return -1;
    }

    coding_bg_spawn_result_t spawned;
    if (coding_bg_proc_spawn_launch(plan, command, &spawned, err_buf, err_cap) != 0) {
        free(buf);
        pthread_mutex_unlock(&s_bg_lock);
        free(plan);
        return -1;
    }

    bg_slot_t* s = &s_slots[slot_idx];
    memset(s, 0, sizeof(*s));
    s->used = true;
    s->running = true;
    s->is_pty = spawned.is_pty;
    s->pid = spawned.pid;
    s->in_fd = spawned.in_fd;
    s->out_fd = spawned.out_fd;
    s->buf = buf;
    s->exit_code = -1;
    s->started_at = (int64_t)time(NULL);
    s_seq++;
    s->session_id = (int)s_seq;
    snprintf(s->proc_id, sizeof(s->proc_id), "bg_%u", s_seq);
    snprintf(s->command, sizeof(s->command), "%s", command);
    snprintf(s->cwd, sizeof(s->cwd), "%s", plan->sb.eff_cwd);
    free(plan);

    if (out_proc_id && id_cap > 0) {
        snprintf(out_proc_id, id_cap, "%s", s->proc_id);
    }
    if (out_session_id) {
        *out_session_id = s->session_id;
    }

    char proc_id_copy[32];
    snprintf(proc_id_copy, sizeof(proc_id_copy), "%s", s->proc_id);
    pthread_mutex_unlock(&s_bg_lock);

    if (wait_ms < 0) {
        wait_ms = 0;
    }
    if (wait_ms > BG_WAIT_MAX) {
        wait_ms = BG_WAIT_MAX;
    }
    return coding_bg_proc_poll_unified(proc_id_copy,
                                       NULL,
                                       wait_ms,
                                       yield_idle,
                                       auto_reap,
                                       max_out,
                                       NULL,
                                       out_session_id,
                                       out_proc_id,
                                       id_cap,
                                       out_initial_output,
                                       out_running,
                                       out_exit_code,
                                       out_truncated,
                                       err_buf,
                                       err_cap);
}

int
coding_bg_proc_start_pty(const char*        workspace_root,
                         const char* const* extra_dirs,
                         size_t             extra_cnt,
                         const char*        cwd,
                         const char*        command,
                         ai_sandbox_mode_t  sandbox_mode,
                         bool               allow_network,
                         bool               use_pty,
                         int                pty_cols,
                         int                pty_rows,
                         int                wait_ms,
                         char*              out_proc_id,
                         size_t             id_cap,
                         char**             out_initial_output,
                         bool*              out_running,
                         int*               out_exit_code,
                         char*              err_buf,
                         size_t             err_cap)
{
    coding_bg_start_opts_t opts = {
        .shell = NULL,
        .login = false,
        .use_pty = use_pty,
        .pty_cols = pty_cols,
        .pty_rows = pty_rows,
        .wait_ms = wait_ms,
        .auto_reap_on_exit = false,
        .yield_until_idle = false,
        .max_output_bytes = 0,
    };
    return coding_bg_proc_start_unified(workspace_root,
                                        extra_dirs,
                                        extra_cnt,
                                        cwd,
                                        command,
                                        sandbox_mode,
                                        allow_network,
                                        &opts,
                                        out_proc_id,
                                        id_cap,
                                        NULL,
                                        out_initial_output,
                                        out_running,
                                        out_exit_code,
                                        NULL,
                                        err_buf,
                                        err_cap);
}

int
coding_bg_proc_start_ex(const char*        workspace_root,
                        const char* const* extra_dirs,
                        size_t             extra_cnt,
                        const char*        cwd,
                        const char*        command,
                        ai_sandbox_mode_t  sandbox_mode,
                        bool               allow_network,
                        bool               use_pty,
                        int                wait_ms,
                        char*              out_proc_id,
                        size_t             id_cap,
                        char**             out_initial_output,
                        bool*              out_running,
                        int*               out_exit_code,
                        char*              err_buf,
                        size_t             err_cap)
{
    return coding_bg_proc_start_pty(workspace_root,
                                    extra_dirs,
                                    extra_cnt,
                                    cwd,
                                    command,
                                    sandbox_mode,
                                    allow_network,
                                    use_pty,
                                    120,
                                    24,
                                    wait_ms,
                                    out_proc_id,
                                    id_cap,
                                    out_initial_output,
                                    out_running,
                                    out_exit_code,
                                    err_buf,
                                    err_cap);
}

int
coding_bg_proc_start(const char*        workspace_root,
                     const char* const* extra_dirs,
                     size_t             extra_cnt,
                     const char*        cwd,
                     const char*        command,
                     ai_sandbox_mode_t  sandbox_mode,
                     bool               allow_network,
                     int                wait_ms,
                     char*              out_proc_id,
                     size_t             id_cap,
                     char**             out_initial_output,
                     bool*              out_running,
                     int*               out_exit_code,
                     char*              err_buf,
                     size_t             err_cap)
{
    return coding_bg_proc_start_ex(workspace_root,
                                   extra_dirs,
                                   extra_cnt,
                                   cwd,
                                   command,
                                   sandbox_mode,
                                   allow_network,
                                   false,
                                   wait_ms,
                                   out_proc_id,
                                   id_cap,
                                   out_initial_output,
                                   out_running,
                                   out_exit_code,
                                   err_buf,
                                   err_cap);
}

int
coding_bg_proc_poll_unified(const char*          proc_id,
                            const char*          stdin_data,
                            int                  wait_ms,
                            bool                 yield_until_idle,
                            bool                 auto_reap_on_exit,
                            size_t               max_output_bytes,
                            const volatile bool* cancel_token,
                            int*                 out_session_id,
                            char*                out_proc_id,
                            size_t               id_cap,
                            char**               out_chunk,
                            bool*                out_running,
                            int*                 out_exit_code,
                            bool*                out_truncated,
                            char*                err_buf,
                            size_t               err_cap)
{
    if (out_chunk) {
        *out_chunk = NULL;
    }
    if (out_running) {
        *out_running = false;
    }
    if (out_exit_code) {
        *out_exit_code = -1;
    }
    if (out_truncated) {
        *out_truncated = false;
    }
    if (wait_ms < 0) {
        wait_ms = BG_WAIT_DEFAULT;
    }
    if (wait_ms > BG_WAIT_MAX) {
        wait_ms = BG_WAIT_MAX;
    }

    pthread_mutex_lock(&s_bg_lock);
    bg_slot_t* s = find_slot_locked(proc_id);
    if (!s) {
        pthread_mutex_unlock(&s_bg_lock);
        coding_bg_proc_set_err(err_buf, err_cap, "unknown proc_id");
        return -1;
    }

    if (stdin_data && stdin_data[0] && s->in_fd >= 0 && s->running) {
        size_t  len = strlen(stdin_data);
        size_t  off = 0;
        int64_t write_deadline = mono_ms() + 200;
        while (off < len) {
            ssize_t w = write(s->in_fd, stdin_data + off, len - off);
            if (w > 0) {
                off += (size_t)w;
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                int64_t rem = write_deadline - mono_ms();
                if (rem <= 0) {
                    break;
                }
                struct pollfd wpfd = {.fd = s->in_fd, .events = POLLOUT, .revents = 0};
                if (poll(&wpfd, 1, (int)rem) <= 0 ||
                    (wpfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                    break;
                }
            } else {
                break;
            }
        }
    }

    int64_t deadline = mono_ms() + (int64_t)wait_ms;
    size_t  last_buf_len = s->buf_len;
    int64_t last_output_ts = 0;
    for (;;) {
        if (cancel_token && *cancel_token) {
            break;
        }
        slot_drain_locked(s);
        slot_reap_locked(s);
        int64_t now = mono_ms();
        if (s->buf_len > last_buf_len) {
            last_buf_len = s->buf_len;
            last_output_ts = now;
        }
        if (!s->running && s->out_fd < 0) {
            break;
        }
        if (yield_until_idle) {
            if (s->read_cursor < s->buf_len && last_output_ts > 0 &&
                (now - last_output_ts) >= BG_IDLE_YIELD_MS) {
                break;
            }
        } else if (s->read_cursor < s->buf_len && wait_ms > 0) {
            /* Brief drain then return available output promptly */
            break;
        }
        if (now >= deadline) {
            break;
        }
        int pfd_fd = s->out_fd;
        if (pfd_fd < 0) {
            pthread_mutex_unlock(&s_bg_lock);
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 25000000L};
            nanosleep(&ts, NULL);
            pthread_mutex_lock(&s_bg_lock);
            s = find_slot_locked(proc_id);
            if (!s) {
                pthread_mutex_unlock(&s_bg_lock);
                coding_bg_proc_set_err(err_buf, err_cap, "process removed during poll");
                return -1;
            }
            continue;
        }
        int remain = (int)(deadline - now);
        if (remain > 25) {
            remain = 25;
        }
        pthread_mutex_unlock(&s_bg_lock);
        struct pollfd pfd = {.fd = pfd_fd, .events = POLLIN | POLLHUP, .revents = 0};
        (void)poll(&pfd, 1, remain);
        pthread_mutex_lock(&s_bg_lock);
        s = find_slot_locked(proc_id);
        if (!s) {
            pthread_mutex_unlock(&s_bg_lock);
            coding_bg_proc_set_err(err_buf, err_cap, "process removed during poll");
            return -1;
        }
    }

    slot_drain_locked(s);
    slot_reap_locked(s);
    if (out_session_id) {
        *out_session_id = s->session_id;
    }
    if (out_proc_id && id_cap > 0) {
        snprintf(out_proc_id, id_cap, "%s", s->proc_id);
    }
    char* chunk = slot_consume_locked(s);
    bool  truncated = false;
    if (max_output_bytes > 0 && chunk) {
        size_t clen = strlen(chunk);
        if (clen > max_output_bytes) {
            chunk[max_output_bytes] = '\0';
            truncated = true;
        }
    }
    if (out_chunk) {
        *out_chunk = chunk;
    } else {
        free(chunk);
    }
    if (out_truncated) {
        *out_truncated = truncated;
    }
    bool running = s->running;
    int  exit_code = s->exit_code;
    if (auto_reap_on_exit && !running && s->out_fd < 0) {
        slot_free_locked(s);
    }
    if (out_running) {
        *out_running = running;
    }
    if (out_exit_code) {
        *out_exit_code = exit_code;
    }
    pthread_mutex_unlock(&s_bg_lock);
    return 0;
}

int
coding_bg_proc_poll_cancel(const char*          proc_id,
                           const char*          stdin_data,
                           int                  wait_ms,
                           const volatile bool* cancel_token,
                           char**               out_chunk,
                           bool*                out_running,
                           int*                 out_exit_code,
                           char*                err_buf,
                           size_t               err_cap)
{
    return coding_bg_proc_poll_unified(proc_id,
                                       stdin_data,
                                       wait_ms,
                                       false,
                                       false,
                                       0,
                                       cancel_token,
                                       NULL,
                                       NULL,
                                       0,
                                       out_chunk,
                                       out_running,
                                       out_exit_code,
                                       NULL,
                                       err_buf,
                                       err_cap);
}

int
coding_bg_proc_poll(const char* proc_id,
                    const char* stdin_data,
                    int         wait_ms,
                    char**      out_chunk,
                    bool*       out_running,
                    int*        out_exit_code,
                    char*       err_buf,
                    size_t      err_cap)
{
    return coding_bg_proc_poll_cancel(
        proc_id, stdin_data, wait_ms, NULL, out_chunk, out_running, out_exit_code, err_buf, err_cap);
}

int
coding_bg_proc_stop_signal(const char* proc_id,
                           int         sig,
                           int*        out_exit_code,
                           char*       err_buf,
                           size_t      err_cap)
{
    if (out_exit_code) {
        *out_exit_code = -1;
    }
    if (sig != SIGINT && sig != SIGTERM && sig != SIGKILL) {
        sig = SIGTERM;
    }
    pthread_mutex_lock(&s_bg_lock);
    bg_slot_t* s = find_slot_locked(proc_id);
    if (!s) {
        pthread_mutex_unlock(&s_bg_lock);
        coding_bg_proc_set_err(err_buf, err_cap, "unknown proc_id");
        return -1;
    }
    pid_t pid = s->pid;
    bool  was_running = s->running;
    if (s->in_fd >= 0) {
        if (s->in_fd != s->out_fd) {
            close(s->in_fd);
        }
        s->in_fd = -1;
    }
    if (was_running && pid > 0) {
        (void)kill(-pid, sig);
    }
    pthread_mutex_unlock(&s_bg_lock);

    int exit_code = -1;
    if (was_running && pid > 0) {
        bool reaped = false;
        int  st = 0;
        for (int i = 0; i < 12; i++) {
            pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid) {
                reaped = true;
                break;
            }
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 25000000L};
            nanosleep(&ts, NULL);
        }
        if (!reaped) {
            (void)kill(-pid, SIGKILL);
            for (int i = 0; i < 20; i++) {
                pid_t w = waitpid(pid, &st, WNOHANG);
                if (w == pid || w < 0) {
                    reaped = (w == pid);
                    break;
                }
                struct timespec ts = {.tv_sec = 0, .tv_nsec = 20000000L};
                nanosleep(&ts, NULL);
            }
        }
        if (reaped) {
            if (WIFEXITED(st)) {
                exit_code = WEXITSTATUS(st);
            } else if (WIFSIGNALED(st)) {
                exit_code = 128 + WTERMSIG(st);
            }
        }
    }

    pthread_mutex_lock(&s_bg_lock);
    s = find_slot_locked(proc_id);
    if (s) {
        if (was_running) {
            s->running = false;
            s->exit_code = exit_code;
        } else {
            exit_code = s->exit_code;
        }
        slot_free_locked(s);
    }
    pthread_mutex_unlock(&s_bg_lock);

    if (out_exit_code) {
        *out_exit_code = exit_code;
    }
    return 0;
}

int
coding_bg_proc_stop(const char* proc_id, int* out_exit_code, char* err_buf, size_t err_cap)
{
    return coding_bg_proc_stop_signal(proc_id, SIGTERM, out_exit_code, err_buf, err_cap);
}

int
coding_bg_proc_resize(const char* proc_id, int cols, int rows, char* err_buf, size_t err_cap)
{
    if (!proc_id || !proc_id[0]) {
        coding_bg_proc_set_err(err_buf, err_cap, "proc_id is required");
        return -1;
    }
    if (cols < 20) cols = 20;
    if (cols > 500) cols = 500;
    if (rows < 4) rows = 4;
    if (rows > 200) rows = 200;

    pthread_mutex_lock(&s_bg_lock);
    bg_slot_t* s = find_slot_locked(proc_id);
    if (!s || !s->used || !s->running || !s->is_pty || s->in_fd < 0) {
        pthread_mutex_unlock(&s_bg_lock);
        coding_bg_proc_set_err(err_buf, err_cap, "process is not a running PTY");
        return -1;
    }
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_col = (unsigned short)cols;
    ws.ws_row = (unsigned short)rows;
    int   irc = ioctl(s->in_fd, TIOCSWINSZ, &ws);
    int   saved_err = errno;
    pid_t pid = s->pid;
    pthread_mutex_unlock(&s_bg_lock);

    if (irc != 0) {
        char emsg[128];
        snprintf(emsg, sizeof(emsg), "TIOCSWINSZ failed: %s", strerror(saved_err));
        coding_bg_proc_set_err(err_buf, err_cap, emsg);
        return -1;
    }
    if (pid > 0) {
        if (kill(-pid, SIGWINCH) != 0 && errno == ESRCH) {
            (void)kill(pid, SIGWINCH);
        }
    }
    return 0;
}

size_t
coding_bg_proc_list(coding_bg_proc_info_t* out, size_t max_items)
{
    if (!out || max_items == 0) {
        return 0;
    }
    pthread_mutex_lock(&s_bg_lock);
    size_t count = 0;
    for (int i = 0; i < BG_MAX_PROCS && count < max_items; i++) {
        if (!s_slots[i].used) {
            continue;
        }
        if (s_slots[i].running) {
            slot_drain_locked(&s_slots[i]);
            slot_reap_locked(&s_slots[i]);
        }
        memset(&out[count], 0, sizeof(out[count]));
        snprintf(out[count].proc_id, sizeof(out[count].proc_id), "%s", s_slots[i].proc_id);
        out[count].session_id = s_slots[i].session_id;
        out[count].pid = s_slots[i].pid;
        snprintf(out[count].command, sizeof(out[count].command), "%s", s_slots[i].command);
        snprintf(out[count].cwd, sizeof(out[count].cwd), "%s", s_slots[i].cwd);
        out[count].running = s_slots[i].running;
        out[count].is_pty = s_slots[i].is_pty;
        out[count].exit_code = s_slots[i].exit_code;
        out[count].started_at = s_slots[i].started_at;
        out[count].total_output_bytes = s_slots[i].total_output_bytes;
        count++;
    }
    pthread_mutex_unlock(&s_bg_lock);
    return count;
}

void
coding_bg_proc_stop_all(void)
{
    char ids[BG_MAX_PROCS][32];
    size_t n = 0;
    pthread_mutex_lock(&s_bg_lock);
    for (int i = 0; i < BG_MAX_PROCS; i++) {
        if (s_slots[i].used) {
            snprintf(ids[n++], 32, "%s", s_slots[i].proc_id);
        }
    }
    pthread_mutex_unlock(&s_bg_lock);
    for (size_t i = 0; i < n; i++) {
        int ignored = 0;
        (void)coding_bg_proc_stop(ids[i], &ignored, NULL, 0);
    }
}

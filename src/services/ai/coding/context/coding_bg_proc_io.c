#include "services/ai/coding/context/coding_bg_proc_slots_priv.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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
        wait_ms = CODING_BG_WAIT_DEFAULT;
    }
    if (wait_ms > CODING_BG_WAIT_MAX) {
        wait_ms = CODING_BG_WAIT_MAX;
    }

    coding_bg_proc_priv_lock();
    coding_bg_slot_t* s = coding_bg_proc_priv_find_slot_locked(proc_id);
    if (!s) {
        coding_bg_proc_priv_unlock();
        coding_bg_proc_set_err(err_buf, err_cap, "unknown proc_id");
        return -1;
    }

    if (stdin_data && stdin_data[0] && s->in_fd >= 0 && s->running) {
        size_t  len = strlen(stdin_data);
        size_t  off = 0;
        int64_t write_deadline = coding_bg_proc_priv_mono_ms() + 200;
        while (off < len) {
            ssize_t w = write(s->in_fd, stdin_data + off, len - off);
            if (w > 0) {
                off += (size_t)w;
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                int64_t rem = write_deadline - coding_bg_proc_priv_mono_ms();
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

    int64_t deadline = coding_bg_proc_priv_mono_ms() + (int64_t)wait_ms;
    size_t  last_buf_len = s->buf_len;
    int64_t last_output_ts = 0;
    for (;;) {
        if (cancel_token && *cancel_token) {
            break;
        }
        coding_bg_proc_priv_slot_drain_locked(s);
        coding_bg_proc_priv_slot_reap_locked(s);
        int64_t now = coding_bg_proc_priv_mono_ms();
        if (s->buf_len > last_buf_len) {
            last_buf_len = s->buf_len;
            last_output_ts = now;
        }
        if (!s->running && s->out_fd < 0) {
            break;
        }
        if (yield_until_idle) {
            if (s->read_cursor < s->buf_len && last_output_ts > 0 &&
                (now - last_output_ts) >= CODING_BG_IDLE_YIELD_MS) {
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
            coding_bg_proc_priv_unlock();
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 25000000L};
            nanosleep(&ts, NULL);
            coding_bg_proc_priv_lock();
            s = coding_bg_proc_priv_find_slot_locked(proc_id);
            if (!s) {
                coding_bg_proc_priv_unlock();
                coding_bg_proc_set_err(err_buf, err_cap, "process removed during poll");
                return -1;
            }
            continue;
        }
        int remain = (int)(deadline - now);
        if (remain > 25) {
            remain = 25;
        }
        coding_bg_proc_priv_unlock();
        struct pollfd pfd = {.fd = pfd_fd, .events = POLLIN | POLLHUP, .revents = 0};
        (void)poll(&pfd, 1, remain);
        coding_bg_proc_priv_lock();
        s = coding_bg_proc_priv_find_slot_locked(proc_id);
        if (!s) {
            coding_bg_proc_priv_unlock();
            coding_bg_proc_set_err(err_buf, err_cap, "process removed during poll");
            return -1;
        }
    }

    coding_bg_proc_priv_slot_drain_locked(s);
    coding_bg_proc_priv_slot_reap_locked(s);
    if (out_session_id) {
        *out_session_id = s->session_id;
    }
    if (out_proc_id && id_cap > 0) {
        snprintf(out_proc_id, id_cap, "%s", s->proc_id);
    }
    char* chunk = coding_bg_proc_priv_slot_consume_locked(s);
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
        coding_bg_proc_priv_slot_free_locked(s);
    }
    if (out_running) {
        *out_running = running;
    }
    if (out_exit_code) {
        *out_exit_code = exit_code;
    }
    coding_bg_proc_priv_unlock();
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
    coding_bg_proc_priv_lock();
    coding_bg_slot_t* s = coding_bg_proc_priv_find_slot_locked(proc_id);
    if (!s) {
        coding_bg_proc_priv_unlock();
        coding_bg_proc_set_err(err_buf, err_cap, "unknown proc_id");
        return -1;
    }
    pid_t pid = s->pid;
    bool  was_running = s->running;
    s->stopping = true;
    if (s->in_fd >= 0) {
        if (s->in_fd != s->out_fd) {
            close(s->in_fd);
        }
        s->in_fd = -1;
    }
    if (was_running && pid > 0) {
        if (kill(-pid, sig) < 0 && errno == ESRCH) {
            (void)kill(pid, sig);
        }
    }
    coding_bg_proc_priv_unlock();

    int exit_code = -1;
    if (was_running && pid > 0) {
        bool reaped = false;
        bool gone = false;
        int  st = 0;
        for (int i = 0; i < 12; i++) {
            pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid) {
                reaped = true;
                break;
            }
            if (w < 0 && errno == ECHILD) {
                gone = true;
                break;
            }
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 25000000L};
            nanosleep(&ts, NULL);
        }
        if (!reaped && !gone) {
            if (kill(-pid, SIGKILL) < 0 && errno == ESRCH) {
                (void)kill(pid, SIGKILL);
            }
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

    coding_bg_proc_priv_lock();
    s = coding_bg_proc_priv_find_slot_locked(proc_id);
    if (s) {
        s->stopping = false;
        if (was_running) {
            s->running = false;
            s->exit_code = exit_code;
        } else {
            exit_code = s->exit_code;
        }
        coding_bg_proc_priv_slot_free_locked(s);
    }
    coding_bg_proc_priv_unlock();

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

    coding_bg_proc_priv_lock();
    coding_bg_slot_t* s = coding_bg_proc_priv_find_slot_locked(proc_id);
    if (!s || !s->used || !s->running || !s->is_pty || s->in_fd < 0) {
        coding_bg_proc_priv_unlock();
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
    coding_bg_proc_priv_unlock();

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

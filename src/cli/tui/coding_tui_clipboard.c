#include "cli/tui/coding_tui_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static pthread_once_t g_sigpipe_once = PTHREAD_ONCE_INIT;

static void
ignore_sigpipe_if_default(void)
{
    struct sigaction old;
    if (sigaction(SIGPIPE, NULL, &old) == 0 && old.sa_handler == SIG_DFL) {
        struct sigaction ign;
        memset(&ign, 0, sizeof(ign));
        ign.sa_handler = SIG_IGN;
        sigemptyset(&ign.sa_mask);
        (void)sigaction(SIGPIPE, &ign, NULL);
    }
}

static void
ensure_sigpipe_ignored(void)
{
    (void)pthread_once(&g_sigpipe_once, ignore_sigpipe_if_default);
}

static const char*
tui_select_sys_clipboard_cmd(void)
{
    const char* wayland = getenv("WAYLAND_DISPLAY");
    const char* display = getenv("DISPLAY");
    if (wayland && wayland[0]) {
        return "command -v wl-copy >/dev/null 2>&1 && wl-copy >/dev/null 2>&1";
    }
    if (display && display[0]) {
        return "if command -v xclip >/dev/null 2>&1; then xclip -selection clipboard >/dev/null 2>&1; "
               "elif command -v xsel >/dev/null 2>&1; then xsel --clipboard --input >/dev/null 2>&1; "
               "else false; fi";
    }
#ifdef __APPLE__
    return "command -v pbcopy >/dev/null 2>&1 && pbcopy >/dev/null 2>&1";
#else
    return NULL;
#endif
}

static void
set_fd_cloexec(int fd)
{
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
    }
}

static bool
tui_sys_clipboard_write(const char*        clip_cmd,
                        const char*        text,
                        size_t             len,
                        int                timeout_ms,
                        const atomic_bool* cancel_flag)
{
    if (!clip_cmd || !text || len == 0) {
        return false;
    }
    ensure_sigpipe_ignored();

    int pfd[2];
    if (pipe(pfd) != 0) {
        return false;
    }
    set_fd_cloexec(pfd[0]);
    set_fd_cloexec(pfd[1]);

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        if (dup2(pfd[0], STDIN_FILENO) < 0) {
            _exit(127);
        }
        int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull >= 0) {
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(pfd[0]);
        close(pfd[1]);
        execl("/bin/sh", "sh", "-c", clip_cmd, (char*)NULL);
        _exit(127);
    }

    (void)setpgid(pid, pid);
    close(pfd[0]);

    int fl = fcntl(pfd[1], F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(pfd[1], F_SETFL, fl | O_NONBLOCK);
    }

    int64_t deadline_ms = tui_monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 1500);
    size_t  off = 0;
    bool    write_err = false;
    bool    timed_out = false;

    while (off < len) {
        if (cancel_flag && atomic_load(cancel_flag)) {
            timed_out = true;
            break;
        }
        int64_t rem = deadline_ms - tui_monotonic_ms();
        if (rem <= 0) {
            timed_out = true;
            break;
        }
        struct pollfd wf = {.fd = pfd[1], .events = POLLOUT, .revents = 0};
        int           slice = rem < 25 ? (int)rem : 25;
        int           prc = poll(&wf, 1, slice);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            write_err = true;
            break;
        }
        if (prc == 0) {
            continue;
        }
        if (wf.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            write_err = true;
            break;
        }
        if (wf.revents & POLLOUT) {
            ssize_t w = write(pfd[1], text + off, len - off);
            if (w > 0) {
                off += (size_t)w;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                continue;
            } else {
                write_err = true;
                break;
            }
        }
    }
    close(pfd[1]);

    int  status = 0;
    bool reaped = false;
    while (!timed_out) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            reaped = true;
            break;
        }
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if ((cancel_flag && atomic_load(cancel_flag)) || tui_monotonic_ms() >= deadline_ms) {
            timed_out = true;
            break;
        }
        struct pollfd dummy = {.fd = -1, .events = 0, .revents = 0};
        (void)poll(&dummy, 0, 10);
    }

    if (!reaped) {
        (void)kill(-pid, SIGKILL);
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        return false;
    }

    return !write_err && !timed_out && off == len && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool
tui_copy_to_clipboard(const char* text, size_t len, bool* out_sys_copied)
{
    if (out_sys_copied) {
        *out_sys_copied = false;
    }
    if (!text || len == 0) {
        return false;
    }
    pico_cli_osc52_copy(text, len);

    const char* clip_cmd = tui_select_sys_clipboard_cmd();
    bool        sys_copied = false;
    if (clip_cmd) {
        sys_copied = tui_sys_clipboard_write(clip_cmd, text, len, 1500, NULL);
    }
    if (out_sys_copied) {
        *out_sys_copied = sys_copied;
    }
    return true;
}

static void*
tui_clip_worker(void* arg)
{
    tui_app_t* app = (tui_app_t*)arg;
    for (;;) {
        pthread_mutex_lock(&app->state_lock);
        if (atomic_load(&app->quit_requested) || !app->clip_pending_text || !app->clip_pending_cmd) {
            app->clip_worker_running = false;
            pthread_mutex_unlock(&app->state_lock);
            break;
        }
        const char* cmd = app->clip_pending_cmd;
        char*       text = app->clip_pending_text;
        size_t      len = app->clip_pending_len;
        size_t      chars = app->clip_pending_chars;
        uint64_t    seq = app->clip_req_seq;
        app->clip_pending_cmd = NULL;
        app->clip_pending_text = NULL;
        app->clip_pending_len = 0;
        app->clip_pending_chars = 0;
        pthread_mutex_unlock(&app->state_lock);

        bool ok = tui_sys_clipboard_write(cmd, text, len, 1500, &app->quit_requested);
        free(text);

        if (ok) {
            bool wake = false;
            pthread_mutex_lock(&app->state_lock);
            if (!atomic_load(&app->quit_requested) && app->clip_req_seq == seq && app->toast_msg[0]) {
                snprintf(app->toast_msg,
                         sizeof(app->toast_msg),
                         " Copied %zu chars (OSC52 + clipboard)",
                         chars);
                app->dirty = true;
                wake = true;
            }
            pthread_mutex_unlock(&app->state_lock);
            if (wake) {
                tui_wake(app);
            }
        }
    }
    return NULL;
}

void
tui_copy_to_clipboard_async(tui_app_t* app, const char* text, size_t len, size_t char_count)
{
    if (!app || !text || len == 0) {
        return;
    }
    const char* clip_cmd = tui_select_sys_clipboard_cmd();
    if (!clip_cmd) {
        return;
    }
    char* copy = (char*)malloc(len);
    if (!copy) {
        return;
    }
    memcpy(copy, text, len);

    pthread_mutex_lock(&app->state_lock);
    free(app->clip_pending_text);
    app->clip_pending_cmd = clip_cmd;
    app->clip_pending_text = copy;
    app->clip_pending_len = len;
    app->clip_pending_chars = char_count;
    app->clip_req_seq++;

    bool      need_spawn = false;
    bool      need_join = false;
    pthread_t prev_thread = {0};
    if (!app->clip_worker_running) {
        app->clip_worker_running = true;
        need_spawn = true;
        if (app->clip_thread_valid) {
            need_join = true;
            prev_thread = app->clip_thread;
            app->clip_thread_valid = false;
        }
    }
    pthread_mutex_unlock(&app->state_lock);

    if (need_join) {
        pthread_join(prev_thread, NULL);
    }
    if (need_spawn) {
        pthread_t th;
        if (pthread_create(&th, NULL, tui_clip_worker, app) == 0) {
            pthread_mutex_lock(&app->state_lock);
            app->clip_thread = th;
            app->clip_thread_valid = true;
            pthread_mutex_unlock(&app->state_lock);
        } else {
            pthread_mutex_lock(&app->state_lock);
            app->clip_worker_running = false;
            free(app->clip_pending_text);
            app->clip_pending_text = NULL;
            app->clip_pending_cmd = NULL;
            app->clip_pending_len = 0;
            app->clip_pending_chars = 0;
            pthread_mutex_unlock(&app->state_lock);
        }
    }
}

void
tui_clip_shutdown(tui_app_t* app)
{
    if (!app) {
        return;
    }
    atomic_store(&app->quit_requested, true);
    pthread_mutex_lock(&app->state_lock);
    bool      need_join = app->clip_thread_valid;
    pthread_t th = app->clip_thread;
    app->clip_thread_valid = false;
    pthread_mutex_unlock(&app->state_lock);

    if (need_join) {
        pthread_join(th, NULL);
    }

    pthread_mutex_lock(&app->state_lock);
    free(app->clip_pending_text);
    app->clip_pending_text = NULL;
    app->clip_pending_cmd = NULL;
    app->clip_pending_len = 0;
    app->clip_pending_chars = 0;
    app->clip_worker_running = false;
    pthread_mutex_unlock(&app->state_lock);
}

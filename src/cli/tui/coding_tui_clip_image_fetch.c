/**
 * @file coding_tui_clip_image_fetch.c
 * @brief System-clipboard image capture for the TUI (coding_tui_clipboard_image.c
 *        file-size split): platform command selection plus the bounded,
 *        timeout-protected child-process stdout capture.
 */
#include "cli/tui/coding_tui_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

const char*
tui_clip_image_select_cmd(void)
{
    const char* wayland = getenv("WAYLAND_DISPLAY");
    const char* display = getenv("DISPLAY");
    if (wayland && wayland[0]) {
        /* wl-paste is the canonical reader; wl-copy can also dump images. */
        return "if command -v wl-paste >/dev/null 2>&1; then "
               "wl-paste --type image/png; "
               "elif command -v wl-copy >/dev/null 2>&1; then "
               "wl-copy --type image/png; "
               "else false; fi";
    }
    if (display && display[0]) {
        return "if command -v xclip >/dev/null 2>&1; then "
               "xclip -selection clipboard -t image/png -o; "
               "elif command -v wl-copy >/dev/null 2>&1; then "
               "wl-copy --type image/png; "
               "else false; fi";
    }
#ifdef __APPLE__
    return "command -v pngpaste >/dev/null 2>&1 && pngpaste -t png";
#else
    return NULL;
#endif
}

/* Run cmd, capture up to max_bytes stdout; returns malloc'd buffer or NULL.
 * Never blocks past timeout_ms; the child is killed on timeout. */
char*
tui_clip_image_capture(const char* cmd,
                       size_t      max_bytes,
                       int         timeout_ms,
                       size_t*     out_len,
                       char**      out_err)
{
    if (out_err) {
        *out_err = NULL;
    }
    if (out_len) {
        *out_len = 0;
    }
    int pfd[2];
    if (pipe(pfd) != 0) {
        return NULL;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return NULL;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) {
                (void)close(devnull);
            }
        }
        close(pfd[0]);
        (void)dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        execl("/bin/sh", "sh", "-c", cmd, (char*)NULL);
        _exit(127);
    }
    close(pfd[1]);

    char*   buf = (char*)malloc(64 * 1024);
    size_t  len = 0;
    size_t  cap = 64 * 1024;
    bool    overflow = false;
    int64_t deadline = tui_monotonic_ms() + timeout_ms;
    bool    timed_out = false;
    bool    read_err = false;

    for (;;) {
        int64_t rem = deadline - tui_monotonic_ms();
        if (rem <= 0) {
            timed_out = true;
            break;
        }
        struct pollfd rf = {.fd = pfd[0], .events = POLLIN, .revents = 0};
        int           slice = rem < 25 ? (int)rem : 25;
        int           prc = poll(&rf, 1, slice);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            read_err = true;
            break;
        }
        if (prc == 0) {
            continue;
        }
        if (rf.revents & POLLIN) {
            for (;;) {
                if (len >= max_bytes) {
                    overflow = true;
                    break;
                }
                if (len == cap) {
                    if (cap >= max_bytes) {
                        overflow = true;
                        break;
                    }
                    size_t ncap = cap * 2;
                    if (ncap > max_bytes) {
                        ncap = max_bytes;
                    }
                    char* nb = (char*)realloc(buf, ncap);
                    if (!nb) {
                        read_err = true;
                        break;
                    }
                    buf = nb;
                    cap = ncap;
                }
                ssize_t r = read(pfd[0], buf + len, cap - len);
                if (r > 0) {
                    len += (size_t)r;
                    continue;
                }
                if (r < 0 && (errno == EINTR || errno == EAGAIN)) {
                    continue;
                }
                break; /* EOF or error */
            }
            if (overflow || read_err) {
                break;
            }
            continue;
        }
        if (rf.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            break;
        }
    }
    close(pfd[0]);

    int  status = 0;
    bool reaped = false;
    while (!timed_out) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            reaped = true;
            break;
        }
        if (r < 0) {
            break;
        }
        if (tui_monotonic_ms() >= deadline) {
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
    }

    if (out_err) {
        if (timed_out) {
            *out_err = strdup("clipboard image read timed out");
        } else if (overflow) {
            *out_err = strdup("clipboard image exceeds 6MB limit");
        } else if (!reaped || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            *out_err = strdup(
                "no image in clipboard (need wl-paste/xclip on Linux, pngpaste on macOS)");
        }
    }
    if (timed_out || overflow || read_err || !reaped || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0 || len == 0) {
        free(buf);
        return NULL;
    }
    /* Binary payload: report the exact byte count instead of relying on a
     * NUL terminator (PNG/JPEG contain NUL bytes; the buffer is not NUL'd). */
    if (out_len) {
        *out_len = len;
    }
    return buf;
}
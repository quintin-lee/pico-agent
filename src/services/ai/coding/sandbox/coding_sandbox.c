#include "services/ai/coding/sandbox/coding_sandbox_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CODING_SHELL_DEFAULT_TIMEOUT_MS 30000
#define CODING_SHELL_MAX_TIMEOUT_MS 300000
#define CODING_SHELL_INLINE_LIMIT 16384
#define CODING_SHELL_HEAD_KEEP 8192
#define CODING_SHELL_TAIL_KEEP 8192

void
coding_shell_result_free(coding_shell_result_t* res)
{
    if (!res) return;
    free(res->stdout_buf);
    free(res->stderr_buf);
    res->stdout_buf = NULL;
    res->stderr_buf = NULL;
}

typedef struct {
    char*  head;
    size_t head_len;
    char*  tail;
    size_t tail_len;
    size_t tail_pos;
    size_t total_len;
    bool   truncated;
    int    spill_fd;
    char   spill_path[256];
} stream_capture_t;

static void
capture_init(stream_capture_t* cap)
{
    memset(cap, 0, sizeof(*cap));
    cap->spill_fd = -1;
}

static void
capture_append(stream_capture_t* cap, const char* data, size_t len)
{
    if (!cap || !data || len == 0) {
        return;
    }
    cap->total_len += len;

    if (!cap->truncated && cap->total_len <= CODING_SHELL_INLINE_LIMIT) {
        size_t need = cap->head_len + len + 1;
        char*  nb = (char*)realloc(cap->head, need);
        if (nb) {
            memcpy(nb + cap->head_len, data, len);
            nb[cap->head_len + len] = '\0';
            cap->head = nb;
            cap->head_len += len;
        }
        return;
    }

    if (!cap->truncated) {
        cap->truncated = true;
        snprintf(cap->spill_path, sizeof(cap->spill_path), "/tmp/pico-agent-cmd-XXXXXX");
        cap->spill_fd = mkstemp(cap->spill_path);
        if (cap->spill_fd >= 0 && cap->head && cap->head_len > 0) {
            ssize_t w = write(cap->spill_fd, cap->head, cap->head_len);
            (void)w;
        }
        if (cap->head_len > CODING_SHELL_HEAD_KEEP) {
            cap->head[CODING_SHELL_HEAD_KEEP] = '\0';
            cap->head_len = CODING_SHELL_HEAD_KEEP;
        }
        cap->tail = (char*)calloc(CODING_SHELL_TAIL_KEEP + 1, 1);
    }

    if (cap->spill_fd >= 0) {
        ssize_t w = write(cap->spill_fd, data, len);
        (void)w;
    }

    if (cap->tail) {
        for (size_t i = 0; i < len; i++) {
            cap->tail[cap->tail_pos] = data[i];
            cap->tail_pos = (cap->tail_pos + 1) % CODING_SHELL_TAIL_KEEP;
            if (cap->tail_len < CODING_SHELL_TAIL_KEEP) {
                cap->tail_len++;
            }
        }
    }
}

static char*
capture_finalize(stream_capture_t* cap)
{
    if (cap->spill_fd >= 0) {
        close(cap->spill_fd);
        cap->spill_fd = -1;
    }
    if (!cap->truncated) {
        char* out = cap->head ? cap->head : strdup("");
        cap->head = NULL;
        free(cap->tail);
        cap->tail = NULL;
        return out;
    }

    size_t hlen = cap->head ? cap->head_len : 0;
    size_t tlen = cap->tail ? cap->tail_len : 0;
    char   marker[320];
    int    mlen = snprintf(marker,
                        sizeof(marker),
                        "\n... [truncated %zu total bytes; full log: %s] ...\n",
                        cap->total_len,
                        cap->spill_path[0] ? cap->spill_path : "unavailable");
    if (mlen < 0) {
        mlen = 0;
    }
    char* out = (char*)malloc(hlen + (size_t)mlen + tlen + 1);
    if (!out) {
        free(cap->head);
        free(cap->tail);
        return strdup("");
    }
    size_t pos = 0;
    if (hlen > 0) {
        memcpy(out + pos, cap->head, hlen);
        pos += hlen;
    }
    if (mlen > 0) {
        memcpy(out + pos, marker, (size_t)mlen);
        pos += (size_t)mlen;
    }
    if (tlen > 0 && cap->tail) {
        if (tlen < CODING_SHELL_TAIL_KEEP) {
            memcpy(out + pos, cap->tail, tlen);
            pos += tlen;
        } else {
            size_t first = CODING_SHELL_TAIL_KEEP - cap->tail_pos;
            memcpy(out + pos, cap->tail + cap->tail_pos, first);
            pos += first;
            memcpy(out + pos, cap->tail, cap->tail_pos);
            pos += cap->tail_pos;
        }
    }
    out[pos] = '\0';
    free(cap->head);
    free(cap->tail);
    cap->head = NULL;
    cap->tail = NULL;
    return out;
}

static void
set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

static int64_t
monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

int
coding_shell_run_ex(const char*            workspace_root,
                    const char* const*     extra_writable_dirs,
                    size_t                 extra_writable_dir_count,
                    const char*            cwd,
                    const char*            command,
                    ai_sandbox_mode_t      sandbox_mode,
                    bool                   allow_network,
                    int                    timeout_ms,
                    const volatile bool*   cancel_token,
                    ai_coding_output_cb    on_output_chunk,
                    void*                  chunk_udata,
                    coding_shell_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    out_res->exit_code = -1;

    if (!command || !command[0]) {
        out_res->stderr_buf = strdup("empty command");
        out_res->stdout_buf = strdup("");
        return -1;
    }

    if (timeout_ms <= 0) {
        timeout_ms = CODING_SHELL_DEFAULT_TIMEOUT_MS;
    }
    if (timeout_ms > CODING_SHELL_MAX_TIMEOUT_MS) {
        timeout_ms = CODING_SHELL_MAX_TIMEOUT_MS;
    }

    coding_sandbox_launch_plan_t* plan =
        (coding_sandbox_launch_plan_t*)calloc(1, sizeof(*plan));
    if (!plan) {
        out_res->stderr_buf = strdup("out of memory");
        out_res->stdout_buf = strdup("");
        return -1;
    }
    char err_buf[256] = {0};
    if (coding_sandbox_plan_prepare(workspace_root,
                                    extra_writable_dirs,
                                    extra_writable_dir_count,
                                    cwd,
                                    sandbox_mode,
                                    allow_network,
                                    plan,
                                    err_buf,
                                    sizeof(err_buf)) != 0) {
        snprintf(out_res->sandbox_backend,
                 sizeof(out_res->sandbox_backend),
                 "%s",
                 plan->backend_name[0] ? plan->backend_name : "unavailable");
        out_res->exit_code = -1;
        out_res->stdout_buf = strdup("");
        out_res->stderr_buf = strdup(err_buf[0] ? err_buf : "sandbox preparation failed");
        free(plan);
        return -1;
    }
    snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "%s", plan->backend_name);

    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe2(out_pipe, O_CLOEXEC) != 0 || pipe2(err_pipe, O_CLOEXEC) != 0) {
        if (out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
        if (err_pipe[0] >= 0) { close(err_pipe[0]); close(err_pipe[1]); }
        free(plan);
        out_res->stdout_buf = strdup("");
        out_res->stderr_buf = strdup("failed to create pipes");
        return -1;
    }

    char** child_env = coding_shell_build_child_env(sandbox_mode);
    pid_t  pid = fork();
    if (pid < 0) {
        free(plan);
        coding_shell_free_child_env(child_env);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        out_res->stdout_buf = strdup("");
        out_res->stderr_buf = strdup("fork failed");
        return -1;
    }

    if (pid == 0) {
        (void)setpgid(0, 0);
        close(out_pipe[0]);
        close(err_pipe[0]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[1]);
        close(err_pipe[1]);

        coding_sandbox_apply_child_hardening(plan->sandbox_mode);
        if (plan->use_bwrap) {
            const char* argv[CODING_SANDBOX_BWRAP_ARGV_CAP];
            size_t      argc = coding_sandbox_build_bwrap_argv(
                plan, true, "/bin/sh", "-c", command, argv, sizeof(argv) / sizeof(argv[0]));
            if (argc == 0) {
                _exit(128); /* fail-closed: never exec a weakened sandbox */
            }
            execvpe("bwrap", (char* const*)argv, child_env);
            _exit(127);
        }

        if (plan->use_landlock) {
            const char* extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
            for (size_t i = 0; i < plan->extra_n; i++) {
                extra_ptrs[i] = plan->extra_real[i];
            }
            if (!coding_landlock_apply_ex(plan->root_real,
                                          extra_ptrs,
                                          plan->extra_n,
                                          plan->sandbox_mode,
                                          false,
                                          plan->allow_network)) {
                _exit(125);
            }
        }
        if (chdir(plan->eff_cwd) != 0) {
            _exit(126);
        }
        {
            char* const sh_argv[] = {(char*)"sh", (char*)"-c", (char*)command, NULL};
            execve("/bin/sh", sh_argv, child_env);
        }
        _exit(127);
    }

    free(plan);
    coding_shell_free_child_env(child_env);

    (void)setpgid(pid, pid);
    close(out_pipe[1]);
    close(err_pipe[1]);
    set_nonblocking(out_pipe[0]);
    set_nonblocking(err_pipe[0]);

    stream_capture_t cap_out;
    stream_capture_t cap_err;
    capture_init(&cap_out);
    capture_init(&cap_err);

    bool    out_open = true;
    bool    err_open = true;
    bool    killed = false;
    int64_t deadline = monotonic_ms() + (int64_t)timeout_ms;

    while (out_open || err_open) {
        if (cancel_token && *cancel_token) {
            out_res->cancelled = true;
            if (!killed) {
                (void)kill(-pid, SIGKILL);
                (void)kill(pid, SIGKILL);
                killed = true;
            }
            break;
        }
        if (monotonic_ms() >= deadline) {
            out_res->timed_out = true;
            if (!killed) {
                (void)kill(-pid, SIGKILL);
                (void)kill(pid, SIGKILL);
                killed = true;
            }
            break;
        }

        struct pollfd pfds[2];
        nfds_t        nfds = 0;
        int           out_idx = -1;
        int           err_idx = -1;
        if (out_open) {
            out_idx = (int)nfds;
            pfds[nfds].fd = out_pipe[0];
            pfds[nfds].events = POLLIN | POLLHUP;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (err_open) {
            err_idx = (int)nfds;
            pfds[nfds].fd = err_pipe[0];
            pfds[nfds].events = POLLIN | POLLHUP;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int prc = poll(pfds, nfds, 50);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        char buf[4096];
        if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            for (;;) {
                ssize_t n = read(out_pipe[0], buf, sizeof(buf) - 1);
                if (n > 0) {
                    buf[n] = '\0';
                    capture_append(&cap_out, buf, (size_t)n);
                    if (on_output_chunk) {
                        on_output_chunk("stdout", buf, chunk_udata);
                    }
                } else if (n == 0) {
                    out_open = false;
                    break;
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    out_open = false;
                    break;
                }
            }
        }
        if (err_idx >= 0 && (pfds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            for (;;) {
                ssize_t n = read(err_pipe[0], buf, sizeof(buf) - 1);
                if (n > 0) {
                    buf[n] = '\0';
                    capture_append(&cap_err, buf, (size_t)n);
                    if (on_output_chunk) {
                        on_output_chunk("stderr", buf, chunk_udata);
                    }
                } else if (n == 0) {
                    err_open = false;
                    break;
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    err_open = false;
                    break;
                }
            }
        }
    }

    close(out_pipe[0]);
    close(err_pipe[0]);

    int status = 0;
    if (killed) {
        /* Cap reaping at ~1s so uninterruptible (D-state) children cannot hang the caller forever. */
        for (int i = 0; i < 40; i++) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid || w < 0) {
                break;
            }
            if (i == 10) {
                /* Retry SIGKILL once to cover any fork/setpgid race. */
                (void)kill(-pid, SIGKILL);
                (void)kill(pid, SIGKILL);
            }
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 25000000L};
            nanosleep(&ts, NULL);
        }
    } else {
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }

    if (out_res->timed_out || out_res->cancelled) {
        out_res->exit_code = -1;
    } else if (WIFEXITED(status)) {
        out_res->exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        out_res->exit_code = 128 + WTERMSIG(status);
    }

    out_res->truncated = cap_out.truncated || cap_err.truncated;
    if (cap_out.spill_path[0]) {
        snprintf(out_res->log_path, sizeof(out_res->log_path), "%s", cap_out.spill_path);
    } else if (cap_err.spill_path[0]) {
        snprintf(out_res->log_path, sizeof(out_res->log_path), "%s", cap_err.spill_path);
    }
    out_res->stdout_buf = capture_finalize(&cap_out);
    out_res->stderr_buf = capture_finalize(&cap_err);
    return 0;
}

int
coding_shell_run(const char*            workspace_root,
                 const char*            cwd,
                 const char*            command,
                 ai_sandbox_mode_t      sandbox_mode,
                 bool                   allow_network,
                 int                    timeout_ms,
                 const volatile bool*   cancel_token,
                 ai_coding_output_cb    on_output_chunk,
                 void*                  chunk_udata,
                 coding_shell_result_t* out_res)
{
    return coding_shell_run_ex(workspace_root,
                               NULL,
                               0,
                               cwd,
                               command,
                               sandbox_mode,
                               allow_network,
                               timeout_ms,
                               cancel_token,
                               on_output_chunk,
                               chunk_udata,
                               out_res);
}

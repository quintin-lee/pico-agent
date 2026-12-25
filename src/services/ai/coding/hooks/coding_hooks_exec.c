#include "services/ai/coding/hooks/coding_hooks_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HOOK_DEFAULT_TIMEOUT_MS 5000
#define HOOK_MAX_TIMEOUT_MS     30000

static int64_t
hook_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static int
effective_hook_timeout_ms(void)
{
    const char* env = getenv("PICO_AGENT_HOOK_TIMEOUT_MS");
    if (env && env[0]) {
        int v = atoi(env);
        if (v >= 200 && v <= HOOK_MAX_TIMEOUT_MS) {
            return v;
        }
    }
    return HOOK_DEFAULT_TIMEOUT_MS;
}

static void
set_fd_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

static void
trim_ws_inplace(char* s)
{
    if (!s) {
        return;
    }
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' ||
                       s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
    size_t start = 0;
    while (s[start] == ' ' || s[start] == '\t' || s[start] == '\n' || s[start] == '\r') {
        start++;
    }
    if (start > 0) {
        memmove(s, s + start, strlen(s + start) + 1);
    }
}

int
coding_hooks_exec_cmd_cancel(const char*          workspace_root,
                             const char*          cmd,
                             const char*          stdin_json,
                             const volatile bool* cancel_token,
                             char*                out_stdout,
                             size_t               stdout_cap,
                             char*                out_stderr,
                             size_t               stderr_cap)
{
    if (out_stdout && stdout_cap > 0) {
        out_stdout[0] = '\0';
    }
    if (out_stderr && stderr_cap > 0) {
        out_stderr[0] = '\0';
    }
    if (!cmd || !cmd[0]) {
        return 0;
    }

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe2(in_pipe, O_CLOEXEC) != 0 || pipe2(out_pipe, O_CLOEXEC) != 0 ||
        pipe2(err_pipe, O_CLOEXEC) != 0) {
        if (in_pipe[0] >= 0) {
            close(in_pipe[0]);
            close(in_pipe[1]);
        }
        if (out_pipe[0] >= 0) {
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        if (err_pipe[0] >= 0) {
            close(err_pipe[0]);
            close(err_pipe[1]);
        }
        return -1;
    }

    char** child_env = coding_shell_build_child_env(AI_SANDBOX_WORKSPACE_WRITE);
    pid_t  pid = fork();
    if (pid < 0) {
        coding_shell_free_child_env(child_env);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        return -1;
    }

    if (pid == 0) {
        (void)setpgid(0, 0);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(err_pipe[0]);
        (void)dup2(in_pipe[0], STDIN_FILENO);
        (void)dup2(out_pipe[1], STDOUT_FILENO);
        (void)dup2(err_pipe[1], STDERR_FILENO);
        if (in_pipe[0] > STDERR_FILENO) {
            close(in_pipe[0]);
        }
        if (out_pipe[1] > STDERR_FILENO) {
            close(out_pipe[1]);
        }
        if (err_pipe[1] > STDERR_FILENO) {
            close(err_pipe[1]);
        }
        if (workspace_root && workspace_root[0]) {
            if (chdir(workspace_root) != 0) {
                /* keep inherited cwd if workspace_root is inaccessible */
            }
        }
        char* const sh_argv[] = {(char*)"sh", (char*)"-c", (char*)cmd, NULL};
        execve("/bin/sh", sh_argv, child_env);
        _exit(127);
    }

    coding_shell_free_child_env(child_env);
    (void)setpgid(pid, pid);
    close(in_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[1]);
    set_fd_nonblock(in_pipe[1]);
    set_fd_nonblock(out_pipe[0]);
    set_fd_nonblock(err_pipe[0]);

    const char* payload = stdin_json ? stdin_json : "{}";
    size_t      payload_len = strlen(payload);
    size_t      in_off = 0;
    bool        in_open = true;
    bool        out_open = true;
    bool        err_open = true;

    char   stdout_buf[CODING_HOOK_MAX_OUTPUT_BYTES];
    char   stderr_buf[CODING_HOOK_MAX_OUTPUT_BYTES];
    size_t out_len = 0;
    size_t err_len = 0;
    stdout_buf[0] = '\0';
    stderr_buf[0] = '\0';

    int64_t deadline = hook_monotonic_ms() + (int64_t)effective_hook_timeout_ms();
    bool    timed_out = false;

    while (in_open || out_open || err_open) {
        if (cancel_token && *cancel_token) {
            timed_out = true;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            break;
        }
        if (hook_monotonic_ms() >= deadline) {
            timed_out = true;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            break;
        }
        struct pollfd pfds[3];
        nfds_t        nfds = 0;
        int           i_idx = -1, o_idx = -1, e_idx = -1;
        if (in_open) {
            i_idx = (int)nfds;
            pfds[nfds++] = (struct pollfd){.fd = in_pipe[1], .events = POLLOUT};
        }
        if (out_open) {
            o_idx = (int)nfds;
            pfds[nfds++] = (struct pollfd){.fd = out_pipe[0], .events = POLLIN | POLLHUP};
        }
        if (err_open) {
            e_idx = (int)nfds;
            pfds[nfds++] = (struct pollfd){.fd = err_pipe[0], .events = POLLIN | POLLHUP};
        }
        int prc = poll(pfds, nfds, 50);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (i_idx >= 0 && (pfds[i_idx].revents & (POLLOUT | POLLHUP | POLLERR))) {
            if (in_off >= payload_len || (pfds[i_idx].revents & (POLLHUP | POLLERR))) {
                close(in_pipe[1]);
                in_pipe[1] = -1;
                in_open = false;
            } else {
                ssize_t w = write(in_pipe[1], payload + in_off, payload_len - in_off);
                if (w > 0) {
                    in_off += (size_t)w;
                    if (in_off >= payload_len) {
                        close(in_pipe[1]);
                        in_pipe[1] = -1;
                        in_open = false;
                    }
                } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                    close(in_pipe[1]);
                    in_pipe[1] = -1;
                    in_open = false;
                }
            }
        }
        if (o_idx >= 0 && (pfds[o_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            char    tmp[1024];
            ssize_t r = read(out_pipe[0], tmp, sizeof(tmp));
            if (r > 0) {
                size_t room = sizeof(stdout_buf) - 1 - out_len;
                size_t take = (size_t)r < room ? (size_t)r : room;
                if (take > 0) {
                    memcpy(stdout_buf + out_len, tmp, take);
                    out_len += take;
                    stdout_buf[out_len] = '\0';
                }
            } else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                out_open = false;
            }
        }
        if (e_idx >= 0 && (pfds[e_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            char    tmp[1024];
            ssize_t r = read(err_pipe[0], tmp, sizeof(tmp));
            if (r > 0) {
                size_t room = sizeof(stderr_buf) - 1 - err_len;
                size_t take = (size_t)r < room ? (size_t)r : room;
                if (take > 0) {
                    memcpy(stderr_buf + err_len, tmp, take);
                    err_len += take;
                    stderr_buf[err_len] = '\0';
                }
            } else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                err_open = false;
            }
        }
    }

    if (in_pipe[1] >= 0) {
        close(in_pipe[1]);
    }
    close(out_pipe[0]);
    close(err_pipe[0]);

    int status = 0;
    if (timed_out) {
        for (int i = 0; i < 20; i++) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid || w < 0) {
                break;
            }
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 20000000L};
            nanosleep(&ts, NULL);
        }
        if (out_stderr && stderr_cap > 0) {
            snprintf(out_stderr, stderr_cap, "hook timed out");
        }
        return -1;
    }

    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }

    trim_ws_inplace(stderr_buf);
    trim_ws_inplace(stdout_buf);
    if (out_stdout && stdout_cap > 0) {
        snprintf(out_stdout, stdout_cap, "%s", stdout_buf);
    }
    if (out_stderr && stderr_cap > 0) {
        snprintf(out_stderr, stderr_cap, "%s", stderr_buf);
    }

    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
}

int
coding_hooks_exec_cmd(const char* workspace_root,
                      const char* cmd,
                      const char* stdin_json,
                      char*       out_stdout,
                      size_t      stdout_cap,
                      char*       out_stderr,
                      size_t      stderr_cap)
{
    return coding_hooks_exec_cmd_cancel(
        workspace_root, cmd, stdin_json, NULL, out_stdout, stdout_cap, out_stderr, stderr_cap);
}

int
coding_hooks_exec_cmd_simple(const char* workspace_root,
                             const char* cmd,
                             const char* stdin_json,
                             char*       out_msg,
                             size_t      msg_cap)
{
    char so[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
    char se[CODING_HOOK_MAX_OUTPUT_BYTES] = {0};
    int  rc = coding_hooks_exec_cmd(workspace_root, cmd, stdin_json, so, sizeof(so), se, sizeof(se));
    if (out_msg && msg_cap > 0) {
        snprintf(out_msg, msg_cap, "%s", se[0] ? se : so);
    }
    return rc;
}

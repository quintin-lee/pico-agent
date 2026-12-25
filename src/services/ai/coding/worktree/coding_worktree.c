#include "services/ai/coding/worktree/coding_worktree_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void
wt_set_err(char* err_buf, size_t err_cap, const char* msg)
{
    if (err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "%s", msg ? msg : "worktree error");
    }
}

bool
wt_trim_newline(char* s)
{
    if (!s) {
        return false;
    }
    size_t len = strlen(s);
    bool   trimmed = false;
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) {
        s[--len] = '\0';
        trimmed = true;
    }
    return trimmed;
}

uint64_t
wt_fnv1a64(const char* s)
{
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char* p = (const unsigned char*)(s ? s : ""); *p; p++) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

bool
wt_mkdir_p(const char* path, mode_t mode)
{
    if (!path || !path[0]) {
        return false;
    }
    char tmp[PATH_MAX];
    int  n = snprintf(tmp, sizeof(tmp), "%s", path);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        return false;
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return false;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

bool
wt_get_pico_home(char* out, size_t cap)
{
    const char* env = getenv("PICO_AGENT_HOME");
    if (env && env[0]) {
        int n = snprintf(out, cap, "%s", env);
        return (n > 0 && (size_t)n < cap);
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        int n = snprintf(out, cap, "%s/.pico-agent", home);
        return (n > 0 && (size_t)n < cap);
    }
    return false;
}

int
wt_git_exec_dyn(const char*        cwd,
                char* const        argv[],
                const char*        stdin_data,
                size_t             stdin_len,
                char**             out_stdout,
                size_t*            out_stdout_len,
                char*              err_buf,
                size_t             err_cap,
                size_t             max_out)
{
    int out_p[2] = {-1, -1};
    int err_p[2] = {-1, -1};
    int in_p[2] = {-1, -1};
    if (pipe2(out_p, O_CLOEXEC) != 0 || pipe2(err_p, O_CLOEXEC) != 0) {
        if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
        if (err_p[0] >= 0) { close(err_p[0]); close(err_p[1]); }
        return -1;
    }
    if (stdin_data && pipe2(in_p, O_CLOEXEC) != 0) {
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        if (in_p[0] >= 0) { close(in_p[0]); close(in_p[1]); }
        return -1;
    }
    if (pid == 0) {
        if (cwd && cwd[0] && chdir(cwd) != 0) {
            _exit(127);
        }
        if (in_p[0] >= 0) {
            dup2(in_p[0], STDIN_FILENO);
            close(in_p[0]);
            close(in_p[1]);
        } else {
            int dn = open("/dev/null", O_RDONLY);
            if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
        }
        dup2(out_p[1], STDOUT_FILENO);
        dup2(err_p[1], STDERR_FILENO);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        setenv("GIT_TERMINAL_PROMPT", "0", 1);
        execvp("git", argv);
        _exit(127);
    }

    close(out_p[1]);
    close(err_p[1]);
    if (in_p[0] >= 0) {
        close(in_p[0]);
    }
    int f_out = fcntl(out_p[0], F_GETFL, 0);
    if (f_out >= 0) (void)fcntl(out_p[0], F_SETFL, f_out | O_NONBLOCK);
    int f_err = fcntl(err_p[0], F_GETFL, 0);
    if (f_err >= 0) (void)fcntl(err_p[0], F_SETFL, f_err | O_NONBLOCK);
    int in_fd = in_p[1];
    if (in_fd >= 0) {
        if (stdin_len == 0) {
            close(in_fd);
            in_fd = -1;
        } else {
            int f_in = fcntl(in_fd, F_GETFL, 0);
            if (f_in >= 0) (void)fcntl(in_fd, F_SETFL, f_in | O_NONBLOCK);
        }
    }

    size_t cap = 4096;
    size_t len = 0;
    char*  buf = (char*)malloc(cap);
    if (!buf) {
        if (in_fd >= 0) close(in_fd);
        close(out_p[0]);
        close(err_p[0]);
        kill(pid, SIGKILL);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        return -1;
    }
    buf[0] = '\0';
    char   ebuf[1024];
    size_t elen = 0;
    ebuf[0] = '\0';
    size_t in_off = 0;
    int    out_fd = out_p[0];
    int    err_fd = err_p[0];
    struct timespec start_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);
    int64_t deadline_ms = (int64_t)start_ts.tv_sec * 1000LL + start_ts.tv_nsec / 1000000LL + 60000LL;
    bool    timed_out = false;

    while (in_fd >= 0 || out_fd >= 0 || err_fd >= 0) {
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        int64_t now_ms = (int64_t)now_ts.tv_sec * 1000LL + now_ts.tv_nsec / 1000000LL;
        if (now_ms >= deadline_ms) {
            timed_out = true;
            kill(pid, SIGKILL);
            break;
        }
        struct pollfd pfds[3];
        nfds_t        nf = 0;
        int           idx_in = -1, idx_out = -1, idx_err = -1;
        if (in_fd >= 0) {
            idx_in = (int)nf;
            pfds[nf++] = (struct pollfd){.fd = in_fd, .events = POLLOUT, .revents = 0};
        }
        if (out_fd >= 0) {
            idx_out = (int)nf;
            pfds[nf++] = (struct pollfd){.fd = out_fd, .events = POLLIN, .revents = 0};
        }
        if (err_fd >= 0) {
            idx_err = (int)nf;
            pfds[nf++] = (struct pollfd){.fd = err_fd, .events = POLLIN, .revents = 0};
        }
        int wait_ms = (int)(deadline_ms - now_ms);
        if (wait_ms > 500) wait_ms = 500;
        int prc = poll(pfds, nf, wait_ms);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (idx_in >= 0 && (pfds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP))) {
            ssize_t w = write(in_fd, stdin_data + in_off, stdin_len - in_off);
            if (w > 0) {
                in_off += (size_t)w;
                if (in_off >= stdin_len) {
                    close(in_fd);
                    in_fd = -1;
                }
            } else if (w < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                /* retry */
            } else {
                close(in_fd);
                in_fd = -1;
            }
        }
        if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLERR | POLLHUP))) {
            char    chunk[4096];
            ssize_t r = read(out_fd, chunk, sizeof(chunk));
            if (r > 0) {
                if (len + 1 < max_out) {
                    size_t take = (size_t)r;
                    if (len + take + 1 > max_out) take = max_out - len - 1;
                    if (len + take + 1 > cap) {
                        size_t ncap = cap * 2;
                        while (ncap < len + take + 1) ncap *= 2;
                        char* nb = (char*)realloc(buf, ncap);
                        if (nb) { buf = nb; cap = ncap; } else { take = 0; }
                    }
                    if (take > 0) {
                        memcpy(buf + len, chunk, take);
                        len += take;
                        buf[len] = '\0';
                    }
                }
            } else if (r == 0 || (r < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                close(out_fd);
                out_fd = -1;
            }
        }
        if (idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLERR | POLLHUP))) {
            char    chunk[1024];
            ssize_t r = read(err_fd, chunk, sizeof(chunk));
            if (r > 0) {
                size_t rem = sizeof(ebuf) - 1 - elen;
                size_t take = (size_t)r < rem ? (size_t)r : rem;
                if (take > 0) {
                    memcpy(ebuf + elen, chunk, take);
                    elen += take;
                    ebuf[elen] = '\0';
                }
            } else if (r == 0 || (r < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                close(err_fd);
                err_fd = -1;
            }
        }
    }
    if (in_fd >= 0) close(in_fd);
    if (out_fd >= 0) close(out_fd);
    if (err_fd >= 0) close(err_fd);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int rc = (!timed_out && WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
    if (rc != 0 && err_buf && err_cap > 0) {
        if (timed_out) {
            snprintf(err_buf, err_cap, "git command timed out");
        } else {
        wt_trim_newline(ebuf);
        if (ebuf[0]) {
            snprintf(err_buf, err_cap, "%s", ebuf);
        } else if (buf[0]) {
            wt_trim_newline(buf);
            snprintf(err_buf, err_cap, "%s", buf);
        } else {
            snprintf(err_buf, err_cap, "git command failed");
        }
        }
    }
    if (out_stdout) {
        *out_stdout = buf;
    } else {
        free(buf);
    }
    if (out_stdout_len) {
        *out_stdout_len = len;
    }
    return rc;
}

int
wt_git_exec_buf(const char* cwd, char* const argv[], char* out_buf, size_t out_cap, char* err_buf, size_t err_cap)
{
    char*  tmp = NULL;
    size_t tlen = 0;
    int    rc = wt_git_exec_dyn(cwd, argv, NULL, 0, &tmp, &tlen, err_buf, err_cap, out_cap > 0 ? out_cap : 65536);
    if (out_buf && out_cap > 0) {
        if (tmp) {
            snprintf(out_buf, out_cap, "%s", tmp);
        } else {
            out_buf[0] = '\0';
        }
    }
    free(tmp);
    return rc;
}

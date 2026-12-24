#include "services/ai/coding/worktree/coding_worktree_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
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
    if (pipe(out_p) != 0 || pipe(err_p) != 0) {
        if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
        if (err_p[0] >= 0) { close(err_p[0]); close(err_p[1]); }
        return -1;
    }
    if (stdin_data && pipe(in_p) != 0) {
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
        size_t off = 0;
        while (off < stdin_len) {
            ssize_t w = write(in_p[1], stdin_data + off, stdin_len - off);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) {
                    continue;
                }
                break;
            }
            off += (size_t)w;
        }
        close(in_p[1]);
    }

    size_t cap = 4096;
    size_t len = 0;
    char*  buf = (char*)malloc(cap);
    if (!buf) {
        close(out_p[0]);
        close(err_p[0]);
        int st = 0;
        (void)waitpid(pid, &st, 0);
        return -1;
    }
    buf[0] = '\0';
    for (;;) {
        char    chunk[4096];
        ssize_t r = read(out_p[0], chunk, sizeof(chunk));
        if (r <= 0) {
            if (r < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        if (len + (size_t)r + 1 > max_out) {
            size_t take = (max_out > len + 1) ? (max_out - len - 1) : 0;
            if (take > 0) {
                if (len + take + 1 > cap) {
                    size_t ncap = len + take + 1;
                    char*  nb = (char*)realloc(buf, ncap);
                    if (!nb) {
                        break;
                    }
                    buf = nb;
                    cap = ncap;
                }
                memcpy(buf + len, chunk, take);
                len += take;
                buf[len] = '\0';
            }
            continue;
        }
        if (len + (size_t)r + 1 > cap) {
            size_t ncap = cap * 2;
            while (ncap < len + (size_t)r + 1) {
                ncap *= 2;
            }
            char* nb = (char*)realloc(buf, ncap);
            if (!nb) {
                break;
            }
            buf = nb;
            cap = ncap;
        }
        memcpy(buf + len, chunk, (size_t)r);
        len += (size_t)r;
        buf[len] = '\0';
    }
    close(out_p[0]);

    char   ebuf[1024];
    size_t elen = 0;
    ebuf[0] = '\0';
    while (elen + 1 < sizeof(ebuf)) {
        ssize_t r = read(err_p[0], ebuf + elen, sizeof(ebuf) - 1 - elen);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        elen += (size_t)r;
        ebuf[elen] = '\0';
    }
    close(err_p[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int rc = (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
    if (rc != 0 && err_buf && err_cap > 0) {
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

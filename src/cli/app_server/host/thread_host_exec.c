#include "cli/app_server/host/thread_host_repo_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

bool
th_is_safe_rel_repo_path(const char* rel)
{
    if (!rel || !rel[0] || rel[0] == '/' || rel[0] == '-') {
        return false;
    }
    for (const char* p = rel; *p; p++) {
        if ((unsigned char)*p < 0x20 || *p == 0x7f) {
            return false;
        }
    }
    const char* seg = rel;
    for (;;) {
        const char* slash = strchr(seg, '/');
        size_t len = slash ? (size_t)(slash - seg) : strlen(seg);
        if (len == 2 && seg[0] == '.' && seg[1] == '.') {
            return false;
        }
        if (!slash) {
            break;
        }
        seg = slash + 1;
    }
    return true;
}

void
th_sanitize_utf8_cap(char** buf, size_t max_bytes, bool* out_truncated)
{
    if (out_truncated) {
        *out_truncated = false;
    }
    if (!buf || !*buf) {
        return;
    }
    char* s = *buf;
    size_t len = strlen(s);
    if (max_bytes > 0 && len > max_bytes) {
        size_t cut = max_bytes;
        while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) {
            cut--;
        }
        const char* note = "\n... [truncated]\n";
        size_t nlen = strlen(note);
        char* nb = (char*)malloc(cut + nlen + 1);
        if (nb) {
            memcpy(nb, s, cut);
            memcpy(nb + cut, note, nlen + 1);
            free(s);
            *buf = nb;
            s = nb;
            len = cut + nlen;
        } else {
            s[cut] = '\0';
            len = cut;
        }
        if (out_truncated) {
            *out_truncated = true;
        }
    }
    unsigned char* u = (unsigned char*)s;
    for (size_t i = 0; i < len;) {
        unsigned char b0 = u[i];
        if (b0 < 0x80) {
            i++;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < len && (u[i + 1] & 0xC0) == 0x80 && b0 >= 0xC2) {
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < len && (u[i + 1] & 0xC0) == 0x80 && (u[i + 2] & 0xC0) == 0x80) {
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < len && (u[i + 1] & 0xC0) == 0x80 && (u[i + 2] & 0xC0) == 0x80 && (u[i + 3] & 0xC0) == 0x80 && b0 <= 0xF4) {
            i += 4;
        } else {
            u[i++] = '?';
        }
    }
}

static void
append_cap_buf(char** dst, size_t* len, size_t* cap, const char* data, size_t n, size_t max_out, bool* trunc)
{
    if (n == 0 || !dst) return;
    if (max_out > 0 && *len >= max_out) {
        if (trunc) *trunc = true;
        return;
    }
    size_t take = n;
    if (max_out > 0 && *len + take > max_out) {
        take = max_out - *len;
        if (trunc) *trunc = true;
    }
    if (*len + take + 1 > *cap) {
        size_t ncap = (*cap ? *cap * 2 : 1024);
        while (ncap < *len + take + 1) ncap *= 2;
        char* nb = (char*)realloc(*dst, ncap);
        if (!nb) {
            if (trunc) *trunc = true;
            return;
        }
        *dst = nb;
        *cap = ncap;
    }
    memcpy(*dst + *len, data, take);
    *len += take;
    (*dst)[*len] = '\0';
}

int
th_exec_argv(const char* cwd,
             char* const argv[],
             const char* stdin_data,
             size_t      stdin_len,
             int         timeout_ms,
             size_t      max_out,
             char**      out_stdout,
             char**      out_stderr,
             int*        out_exit,
             bool*       out_truncated,
             char*       err_buf,
             size_t      err_cap)
{
    if (out_stdout) *out_stdout = NULL;
    if (out_stderr) *out_stderr = NULL;
    if (out_exit) *out_exit = -1;
    if (out_truncated) *out_truncated = false;
    if (!argv || !argv[0]) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "missing command argv");
        return -1;
    }
    if (timeout_ms <= 0) timeout_ms = TH_EXEC_TIMEOUT_MS;
    if (max_out == 0) max_out = TH_CMD_MAX_BYTES;

    int in_p[2] = {-1, -1}, out_p[2] = {-1, -1}, err_p[2] = {-1, -1};
    if (pipe2(out_p, O_CLOEXEC) != 0 || pipe2(err_p, O_CLOEXEC) != 0) {
        if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
        if (err_p[0] >= 0) { close(err_p[0]); close(err_p[1]); }
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "pipe2 failed");
        return -1;
    }
    if (stdin_data && pipe2(in_p, O_CLOEXEC) != 0) {
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "stdin pipe2 failed");
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        if (in_p[0] >= 0) { close(in_p[0]); close(in_p[1]); }
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "fork failed");
        return -1;
    }
    if (pid == 0) {
        if (cwd && cwd[0] && chdir(cwd) != 0) _exit(126);
        if (in_p[0] >= 0) {
            (void)dup2(in_p[0], STDIN_FILENO);
            close(in_p[0]); close(in_p[1]);
        } else {
            int dn = open("/dev/null", O_RDONLY);
            if (dn >= 0) { (void)dup2(dn, STDIN_FILENO); close(dn); }
        }
        (void)dup2(out_p[1], STDOUT_FILENO);
        (void)dup2(err_p[1], STDERR_FILENO);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        execvp(argv[0], argv);
        _exit(errno == ENOENT ? 127 : 126);
    }

    if (in_p[0] >= 0) close(in_p[0]);
    close(out_p[1]);
    close(err_p[1]);
    (void)fcntl(out_p[0], F_SETFL, fcntl(out_p[0], F_GETFL, 0) | O_NONBLOCK);
    (void)fcntl(err_p[0], F_SETFL, fcntl(err_p[0], F_GETFL, 0) | O_NONBLOCK);
    if (in_p[1] >= 0) (void)fcntl(in_p[1], F_SETFL, fcntl(in_p[1], F_GETFL, 0) | O_NONBLOCK);

    char* obuf = NULL; size_t olen = 0, ocap = 0;
    char* ebuf = NULL; size_t elen = 0, ecap = 0;
    size_t in_off = 0;
    bool trunc = false, timed_out = false;
    int64_t deadline = th_now_ms() + timeout_ms;
    char tmp[8192];

    while (out_p[0] >= 0 || err_p[0] >= 0 || in_p[1] >= 0) {
        int64_t rem = deadline - th_now_ms();
        if (rem <= 0) {
            timed_out = true;
            (void)kill(pid, SIGKILL);
            break;
        }
        struct pollfd pfds[3];
        nfds_t nf = 0;
        int i_idx = -1, o_idx = -1, e_idx = -1;
        if (in_p[1] >= 0) { i_idx = (int)nf; pfds[nf++] = (struct pollfd){in_p[1], POLLOUT, 0}; }
        if (out_p[0] >= 0) { o_idx = (int)nf; pfds[nf++] = (struct pollfd){out_p[0], POLLIN, 0}; }
        if (err_p[0] >= 0) { e_idx = (int)nf; pfds[nf++] = (struct pollfd){err_p[0], POLLIN, 0}; }
        int pr = poll(pfds, nf, (int)(rem > 200 ? 200 : rem));
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (i_idx >= 0 && (pfds[i_idx].revents & (POLLOUT | POLLERR | POLLHUP))) {
            if (in_off >= stdin_len) {
                close(in_p[1]); in_p[1] = -1;
            } else {
                ssize_t w = write(in_p[1], stdin_data + in_off, stdin_len - in_off);
                if (w > 0) {
                    in_off += (size_t)w;
                    if (in_off >= stdin_len) { close(in_p[1]); in_p[1] = -1; }
                } else if (w < 0 && errno != EAGAIN && errno != EINTR) {
                    close(in_p[1]); in_p[1] = -1;
                }
            }
        }
        if (o_idx >= 0 && (pfds[o_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            for (;;) {
                ssize_t r = read(out_p[0], tmp, sizeof(tmp));
                if (r > 0) append_cap_buf(&obuf, &olen, &ocap, tmp, (size_t)r, max_out, &trunc);
                else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
                    close(out_p[0]); out_p[0] = -1; break;
                } else break;
            }
        }
        if (e_idx >= 0 && (pfds[e_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            for (;;) {
                ssize_t r = read(err_p[0], tmp, sizeof(tmp));
                if (r > 0) append_cap_buf(&ebuf, &elen, &ecap, tmp, (size_t)r, 32768, NULL);
                else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
                    close(err_p[0]); err_p[0] = -1; break;
                } else break;
            }
        }
    }
    if (in_p[1] >= 0) close(in_p[1]);
    if (out_p[0] >= 0) close(out_p[0]);
    if (err_p[0] >= 0) close(err_p[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? (128 + WTERMSIG(status)) : -1);
    if (timed_out) {
        free(obuf); free(ebuf);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "command timed out after %d ms", timeout_ms);
        return -1;
    }
    if (out_stdout) *out_stdout = obuf ? obuf : strdup("");
    else free(obuf);
    if (out_stderr) *out_stderr = ebuf ? ebuf : strdup("");
    else free(ebuf);
    if (out_exit) *out_exit = code;
    if (out_truncated) *out_truncated = trunc;
    return 0;
}

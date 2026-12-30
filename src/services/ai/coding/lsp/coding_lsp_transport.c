#include "services/ai/coding/lsp/coding_lsp_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/tools/mcp/mcp_client.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

int64_t
coding_lsp_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static bool
is_unreserved_uri_char(unsigned char ch)
{
    return isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~' || ch == '/';
}

int
coding_lsp_path_to_uri(const char* abs_path, char* out, size_t cap)
{
    if (!abs_path || abs_path[0] != '/' || !out || cap < 16) {
        return -1;
    }
    static const char hex[] = "0123456789ABCDEF";
    size_t pos = (size_t)snprintf(out, cap, "file://");
    for (const unsigned char* p = (const unsigned char*)abs_path; *p; p++) {
        if (is_unreserved_uri_char(*p)) {
            if (pos + 2 >= cap) return -1;
            out[pos++] = (char)*p;
        } else {
            if (pos + 4 >= cap) return -1;
            out[pos++] = '%';
            out[pos++] = hex[(*p >> 4) & 0x0F];
            out[pos++] = hex[*p & 0x0F];
        }
    }
    out[pos] = '\0';
    return 0;
}

static int
hex_val(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

int
coding_lsp_uri_to_path(const char* uri, char* out, size_t cap)
{
    if (!uri || !out || cap < 2) {
        return -1;
    }
    const char* p = uri;
    if (strncmp(p, "file://", 7) == 0) {
        p += 7;
        if (strncmp(p, "localhost/", 10) == 0) p += 9;
    } else if (p[0] != '/') {
        return -1;
    }
    size_t pos = 0;
    while (*p) {
        if (pos + 2 >= cap) return -1;
        if (*p == '%' && p[1] && p[2]) {
            int hi = hex_val(p[1]);
            int lo = hex_val(p[2]);
            if (hi >= 0 && lo >= 0) {
                out[pos++] = (char)((hi << 4) | lo);
                p += 3;
                continue;
            }
        }
        out[pos++] = *p++;
    }
    out[pos] = '\0';
    return 0;
}

void
coding_lsp_drain_stderr(coding_lsp_client_t* c)
{
    if (!c || c->err_fd < 0) return;
    char tmp[256];
    for (;;) {
        ssize_t n = read(c->err_fd, tmp, sizeof(tmp));
        if (n <= 0) break;
        size_t take = (size_t)n;
        if (take > sizeof(tmp)) take = sizeof(tmp);
        size_t len = strlen(c->stderr_tail);
        size_t cap = sizeof(c->stderr_tail) - 1;
        if (take >= cap) {
            memcpy(c->stderr_tail, tmp, take);
            c->stderr_tail[take] = '\0';
        } else {
            if (len + take > cap) {
                size_t drop = len + take - cap;
                memmove(c->stderr_tail, c->stderr_tail + drop, len - drop);
                len -= drop;
            }
            memcpy(c->stderr_tail + len, tmp, take);
            c->stderr_tail[len + take] = '\0';
        }
    }
}

static int
write_all_cancel(coding_lsp_client_t* c, const char* data, size_t len, int64_t deadline_ms,
                 const volatile bool* cancel, char* err, size_t err_cap)
{
    size_t off = 0;
    while (off < len) {
        if (cancel && *cancel) {
            if (err && err_cap) snprintf(err, err_cap, "lsp request cancelled");
            return -1;
        }
        int64_t rem = deadline_ms - coding_lsp_now_ms();
        if (rem <= 0) {
            if (err && err_cap) snprintf(err, err_cap, "lsp write timeout");
            return -1;
        }
        struct pollfd pfd = {.fd = c->write_fd, .events = POLLOUT, .revents = 0};
        int prc = poll(&pfd, 1, rem > 50 ? 50 : (int)rem);
        if (prc < 0) {
            if (errno == EINTR) continue;
            if (err && err_cap) snprintf(err, err_cap, "lsp write poll failed");
            return -1;
        }
        if (prc == 0) continue;
        ssize_t n = write(c->write_fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            if (err && err_cap) snprintf(err, err_cap, "lsp write failed: %s", strerror(errno));
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

int
coding_lsp_write_json(coding_lsp_client_t* c, const csilk_json_t* msg, int64_t deadline_ms,
                      const volatile bool* cancel, char* err, size_t err_cap)
{
    if (!c || c->write_fd < 0 || !msg) return -1;
    size_t body_len = 0;
    char* body = csilk_json_serialize(msg, &body_len);
    if (!body) return -1;
    char hdr[64];
    int hlen = snprintf(hdr, sizeof(hdr), "Content-Length: %zu\r\n\r\n", body_len);
    int rc = write_all_cancel(c, hdr, (size_t)hlen, deadline_ms, cancel, err, err_cap);
    if (rc == 0) {
        rc = write_all_cancel(c, body, body_len, deadline_ms, cancel, err, err_cap);
    }
    free(body);
    return rc;
}

static int
rbuf_fill(coding_lsp_client_t* c, int64_t deadline_ms, const volatile bool* cancel,
          char* err, size_t err_cap)
{
    if (c->rhead > 0) {
        size_t avail = c->rtail - c->rhead;
        if (avail > 0) memmove(c->rbuf, c->rbuf + c->rhead, avail);
        c->rhead = 0;
        c->rtail = avail;
    }
    if (c->rtail + 4096 > c->rcap) {
        size_t ncap = c->rcap ? c->rcap * 2 : 8192;
        if (ncap > CODING_LSP_MAX_FRAME_SIZE + 4096) ncap = CODING_LSP_MAX_FRAME_SIZE + 4096;
        if (c->rtail >= ncap) {
            if (err && err_cap) snprintf(err, err_cap, "lsp frame too large");
            return -1;
        }
        char* nb = (char*)realloc(c->rbuf, ncap);
        if (!nb) return -1;
        c->rbuf = nb;
        c->rcap = ncap;
    }
    for (;;) {
        coding_lsp_drain_stderr(c);
        if (cancel && *cancel) {
            if (err && err_cap) snprintf(err, err_cap, "lsp request cancelled");
            return -1;
        }
        int64_t rem = deadline_ms - coding_lsp_now_ms();
        if (rem <= 0) {
            if (err && err_cap) snprintf(err, err_cap, "lsp read timeout");
            return -2;
        }
        struct pollfd pfd = {.fd = c->read_fd, .events = POLLIN, .revents = 0};
        int prc = poll(&pfd, 1, rem > 50 ? 50 : (int)rem);
        if (prc < 0) {
            if (errno == EINTR) continue;
            if (err && err_cap) snprintf(err, err_cap, "lsp read poll failed");
            return -1;
        }
        if (prc == 0) continue;
        ssize_t n = read(c->read_fd, c->rbuf + c->rtail, c->rcap - c->rtail);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            if (err && err_cap) snprintf(err, err_cap, "lsp read failed: %s", strerror(errno));
            return -1;
        }
        if (n == 0) {
            if (err && err_cap) snprintf(err, err_cap, "lsp server closed stdout");
            return -1;
        }
        c->rtail += (size_t)n;
        return 0;
    }
}

static int
parse_content_length(const char* hdr, size_t len, size_t* out_len)
{
    const char* p = hdr;
    const char* end = hdr + len;
    while (p < end) {
        const char* nl = memchr(p, '\n', (size_t)(end - p));
        size_t l = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (l >= 15 && strncasecmp(p, "Content-Length:", 15) == 0) {
            const char* v = p + 15;
            while (v < p + l && (*v == ' ' || *v == '\t')) v++;
            char* ep = NULL;
            long val = strtol(v, &ep, 10);
            if (ep == v || val < 0 || val > CODING_LSP_MAX_FRAME_SIZE) return -1;
            *out_len = (size_t)val;
            return 0;
        }
        p = nl ? nl + 1 : end;
    }
    return -1;
}

csilk_json_t*
coding_lsp_read_json_status(coding_lsp_client_t* c, int64_t deadline_ms,
                            const volatile bool* cancel, int* out_status,
                            char* err, size_t err_cap)
{
    if (out_status) *out_status = -1;
    if (!c || c->read_fd < 0) return NULL;
    size_t content_len = 0;
    size_t hdr_total = 0;
    for (;;) {
        size_t avail = c->rtail - c->rhead;
        const char* base = c->rbuf + c->rhead;
        const char* sep = NULL;
        size_t sep_len = 0;
        for (size_t i = 0; i + 1 < avail; i++) {
            if (base[i] == '\r' && base[i + 1] == '\n' && i + 3 < avail &&
                base[i + 2] == '\r' && base[i + 3] == '\n') {
                sep = base + i;
                sep_len = 4;
                break;
            }
            if (base[i] == '\n' && base[i + 1] == '\n') {
                sep = base + i;
                sep_len = 2;
                break;
            }
        }
        if (sep) {
            size_t hlen = (size_t)(sep - base);
            if (parse_content_length(base, hlen, &content_len) != 0) {
                if (err && err_cap) snprintf(err, err_cap, "invalid lsp Content-Length header");
                return NULL;
            }
            hdr_total = hlen + sep_len;
            break;
        }
        if (avail > 8192) {
            if (err && err_cap) snprintf(err, err_cap, "lsp header too large");
            return NULL;
        }
        int frc = rbuf_fill(c, deadline_ms, cancel, err, err_cap);
        if (frc != 0) { if (out_status) *out_status = frc; return NULL; }
    }
    while (c->rtail - c->rhead < hdr_total + content_len) {
        int frc = rbuf_fill(c, deadline_ms, cancel, err, err_cap);
        if (frc != 0) { if (out_status) *out_status = frc; return NULL; }
    }
    c->rhead += hdr_total;
    char* tmp = (char*)malloc(content_len + 1);
    if (!tmp) return NULL;
    memcpy(tmp, c->rbuf + c->rhead, content_len);
    tmp[content_len] = '\0';
    c->rhead += content_len;
    csilk_json_t* msg = csilk_json_parse(tmp);
    free(tmp);
    if (!msg && err && err_cap) snprintf(err, err_cap, "invalid lsp json payload");
    if (msg && out_status) *out_status = 0;
    return msg;
}

csilk_json_t*
coding_lsp_read_json(coding_lsp_client_t* c, int64_t deadline_ms,
                     const volatile bool* cancel, char* err, size_t err_cap)
{
    return coding_lsp_read_json_status(c, deadline_ms, cancel, NULL, err, err_cap);
}

static bool
env_entry_blocked(const char* kv)
{
    if (!kv || !kv[0]) return true;
    const char* eq = strchr(kv, '=');
    if (!eq || eq == kv) return true;
    if ((size_t)(eq - kv) == 6 && strncmp(kv, "TMPDIR", 6) == 0) return true;
    return mf_mcp_is_sensitive_env(kv);
}

static int
pipe_cloexec(int fds[2])
{
    return pipe2(fds, O_CLOEXEC);
}

int
coding_lsp_spawn(const coding_lsp_resolved_server_t* spec, const char* workspace_root,
                 ai_sandbox_mode_t sandbox_mode, bool sandbox_enabled,
                 coding_lsp_client_t* out, char* err, size_t err_cap)
{
    int in_p[2] = {-1, -1}, out_p[2] = {-1, -1}, err_p[2] = {-1, -1};
    if (pipe_cloexec(in_p) != 0 || pipe_cloexec(out_p) != 0 || pipe_cloexec(err_p) != 0) {
        if (in_p[0] >= 0) { close(in_p[0]); close(in_p[1]); }
        if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
        if (err_p[0] >= 0) { close(err_p[0]); close(err_p[1]); }
        if (err && err_cap) snprintf(err, err_cap, "pipe failed: %s", strerror(errno));
        return -1;
    }

    size_t env_n = 0;
    for (char** p = environ; p && *p; p++) env_n++;
    char** envp = (char**)calloc(env_n + 4, sizeof(char*));
    size_t ei = 0;
    for (char** p = environ; p && *p; p++) {
        if (!env_entry_blocked(*p)) envp[ei++] = *p;
    }
    envp[ei++] = "TMPDIR=/tmp";
    envp[ei] = NULL;

    const char* cmd_argv[20];
    size_t cmd_argc = 0;
    cmd_argv[cmd_argc++] = spec->command;
    for (size_t i = 0; i < spec->arg_count && cmd_argc < 18; i++) cmd_argv[cmd_argc++] = spec->args[i];
    cmd_argv[cmd_argc] = NULL;

    bool need_sandbox = (sandbox_enabled && sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS);
    bool use_bwrap = (need_sandbox && coding_bwrap_available());
    bool use_landlock = false;
    coding_sandbox_launch_plan_t* plan = NULL;
    const char* bwrap_argv[CODING_SANDBOX_BWRAP_ARGV_CAP];
    if (use_bwrap) {
        plan = (coding_sandbox_launch_plan_t*)calloc(1, sizeof(*plan));
        bool     plan_ready = (plan != NULL &&
                        coding_sandbox_plan_prepare(workspace_root, NULL, 0, workspace_root,
                                                    AI_SANDBOX_READ_ONLY, false, plan, NULL, 0) == 0);
        bool     argv_ready = plan_ready &&
                        coding_sandbox_build_bwrap_exec_argv(plan, false, cmd_argv, cmd_argc,
                                                             bwrap_argv, CODING_SANDBOX_BWRAP_ARGV_CAP) != 0;
        if (plan_ready && !argv_ready) {
            /* Fail closed: an incomplete bwrap argv would silently drop masks /
             * protected binds, so never downgrade to a weaker backend. */
            free(plan);
            free(envp);
            close(in_p[0]); close(in_p[1]);
            close(out_p[0]); close(out_p[1]);
            close(err_p[0]); close(err_p[1]);
            if (err && err_cap) {
                snprintf(err, err_cap, "bwrap argv build failed");
            }
            return -1;
        }
        if (!plan_ready) {
            free(plan);
            plan = NULL;
            use_bwrap = false;
        }
    }
    if (need_sandbox && !use_bwrap) {
        if (coding_landlock_available()) {
            use_landlock = true;
        } else {
            free(envp);
            close(in_p[0]); close(in_p[1]);
            close(out_p[0]); close(out_p[1]);
            close(err_p[0]); close(err_p[1]);
            if (err && err_cap) {
                snprintf(err, err_cap, "LSP sandbox unavailable (neither bwrap nor landlock)");
            }
            return -1;
        }
    }

    pid_t pid = fork();
    if (pid < 0) {
        free(plan);
        free(envp);
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        if (err && err_cap) snprintf(err, err_cap, "fork failed: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        dup2(in_p[0], STDIN_FILENO);
        dup2(out_p[1], STDOUT_FILENO);
        dup2(err_p[1], STDERR_FILENO);
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        if (use_bwrap) {
            coding_sandbox_apply_child_hardening(AI_SANDBOX_READ_ONLY);
            execvpe("bwrap", (char* const*)bwrap_argv, envp);
            _exit(127);
        }
        if (workspace_root && workspace_root[0]) {
            if (chdir(workspace_root) != 0) _exit(126);
        }
        if (use_landlock &&
            !coding_landlock_apply_ex(workspace_root, NULL, 0, AI_SANDBOX_READ_ONLY, false, false)) {
            _exit(126);
        }
        coding_sandbox_apply_child_hardening(sandbox_mode);
        execvpe(cmd_argv[0], (char* const*)cmd_argv, envp);
        _exit(127);
    }

    free(plan);
    free(envp);
    close(in_p[0]);
    close(out_p[1]);
    close(err_p[1]);
    int fl = fcntl(err_p[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(err_p[0], F_SETFL, fl | O_NONBLOCK);
    out->child_pid = pid;
    out->write_fd = in_p[1];
    out->read_fd = out_p[0];
    out->err_fd = err_p[0];
    return 0;
}

void
coding_lsp_terminate_child(coding_lsp_client_t* c)
{
    if (!c) return;
    if (c->write_fd >= 0) { close(c->write_fd); c->write_fd = -1; }
    if (c->read_fd >= 0) { close(c->read_fd); c->read_fd = -1; }
    if (c->err_fd >= 0) { close(c->err_fd); c->err_fd = -1; }
    if (c->child_pid <= 0) return;
    int status = 0;
    if (waitpid(c->child_pid, &status, WNOHANG) == c->child_pid) {
        c->child_pid = -1;
        return;
    }
    kill(c->child_pid, SIGTERM);
    int64_t deadline = coding_lsp_now_ms() + 200;
    while (coding_lsp_now_ms() < deadline) {
        if (waitpid(c->child_pid, &status, WNOHANG) == c->child_pid) {
            c->child_pid = -1;
            return;
        }
        struct timespec ts = {0, 20000000L};
        nanosleep(&ts, NULL);
    }
    kill(c->child_pid, SIGKILL);
    while (waitpid(c->child_pid, &status, 0) < 0 && errno == EINTR) {}
    c->child_pid = -1;
}

#include "services/ai/coding/coding_sandbox.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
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
    if (!res) {
        return;
    }
    free(res->stdout_buf);
    free(res->stderr_buf);
    res->stdout_buf = NULL;
    res->stderr_buf = NULL;
}

bool
coding_path_is_within(const char* canonical_root, const char* candidate)
{
    if (!canonical_root || !canonical_root[0] || !candidate || !candidate[0]) {
        return false;
    }
    size_t rlen = strlen(canonical_root);
    if (rlen == 1 && canonical_root[0] == '/') {
        return candidate[0] == '/';
    }
    if (strncmp(candidate, canonical_root, rlen) != 0) {
        return false;
    }
    return candidate[rlen] == '\0' || candidate[rlen] == '/';
}

static bool
is_protected_git_path(const char* canonical_root, const char* resolved)
{
    if (!coding_path_is_within(canonical_root, resolved)) {
        return false;
    }
    size_t      rlen = strlen(canonical_root);
    const char* rel = resolved + rlen;
    if (rel[0] == '/') {
        rel++;
    }
    static const char* const k_protected[] = {
        ".git/hooks",
        ".git/config",
        ".git/objects",
        ".git/HEAD",
    };
    for (size_t i = 0; i < sizeof(k_protected) / sizeof(k_protected[0]); i++) {
        size_t plen = strlen(k_protected[i]);
        if (strncmp(rel, k_protected[i], plen) == 0 &&
            (rel[plen] == '\0' || rel[plen] == '/')) {
            return true;
        }
    }
    return false;
}

static size_t
canonicalize_extra_dirs(const char* const* extra_dirs,
                        size_t             extra_count,
                        char               out_real[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX])
{
    if (!extra_dirs || extra_count == 0) {
        return 0;
    }
    size_t n = 0;
    for (size_t i = 0; i < extra_count && n < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        if (!extra_dirs[i] || !extra_dirs[i][0]) {
            continue;
        }
        char resolved[PATH_MAX];
        if (realpath(extra_dirs[i], resolved) != NULL) {
            bool dup = false;
            for (size_t j = 0; j < n; j++) {
                if (strcmp(out_real[j], resolved) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                snprintf(out_real[n], PATH_MAX, "%s", resolved);
                n++;
            }
        }
    }
    return n;
}

static bool
has_dotdot_segment(const char* rel)
{
    if (!rel) {
        return false;
    }
    const char* p = rel;
    while (*p) {
        while (*p == '/') {
            p++;
        }
        const char* start = p;
        while (*p && *p != '/') {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            return true;
        }
    }
    return false;
}

static void
set_err(char* buf, size_t cap, const char* msg)
{
    if (buf && cap > 0) {
        snprintf(buf, cap, "%s", msg ? msg : "error");
    }
}

int
coding_resolve_path_ex(const char*        workspace_root,
                       const char* const* extra_writable_dirs,
                       size_t             extra_writable_dir_count,
                       const char*        input_path,
                       bool               for_write,
                       bool               allow_outside_read,
                       bool               allow_protected_git_write,
                       char*              out_path,
                       size_t             out_cap,
                       char*              err_buf,
                       size_t             err_cap)
{
    if (!workspace_root || !workspace_root[0] || !out_path || out_cap < 2) {
        set_err(err_buf, err_cap, "workspace_root is not configured");
        return -1;
    }

    char root_real[PATH_MAX];
    if (!realpath(workspace_root, root_real)) {
        set_err(err_buf, err_cap, "workspace_root does not exist");
        return -1;
    }

    const char* rel_input = (input_path && input_path[0]) ? input_path : ".";
    char        joined[PATH_MAX];
    if (rel_input[0] == '/') {
        if (snprintf(joined, sizeof(joined), "%s", rel_input) >= (int)sizeof(joined)) {
            set_err(err_buf, err_cap, "path too long");
            return -1;
        }
    } else {
        if (strcmp(root_real, "/") == 0) {
            if (snprintf(joined, sizeof(joined), "/%s", rel_input) >= (int)sizeof(joined)) {
                set_err(err_buf, err_cap, "path too long");
                return -1;
            }
        } else {
            if (snprintf(joined, sizeof(joined), "%s/%s", root_real, rel_input) >=
                (int)sizeof(joined)) {
                set_err(err_buf, err_cap, "path too long");
                return -1;
            }
        }
    }

    char resolved[PATH_MAX];
    if (realpath(joined, resolved) == NULL) {
        /* Target may not exist yet: canonicalize nearest existing ancestor. */
        if (has_dotdot_segment(rel_input)) {
            set_err(err_buf, err_cap, "path traversal ('..') denied for non-existent path");
            return -1;
        }
        char ancestor[PATH_MAX];
        char tail[PATH_MAX];
        snprintf(ancestor, sizeof(ancestor), "%s", joined);
        tail[0] = '\0';

        char ancestor_real[PATH_MAX];
        bool found = false;
        for (;;) {
            if (realpath(ancestor, ancestor_real) != NULL) {
                found = true;
                break;
            }
            char* slash = strrchr(ancestor, '/');
            if (!slash) {
                break;
            }
            const char* seg = slash + 1;
            if (seg[0] != '\0') {
                char next_tail[PATH_MAX];
                if (tail[0] != '\0') {
                    if (snprintf(next_tail, sizeof(next_tail), "%s/%s", seg, tail) >=
                        (int)sizeof(next_tail)) {
                        set_err(err_buf, err_cap, "path too long");
                        return -1;
                    }
                } else {
                    snprintf(next_tail, sizeof(next_tail), "%s", seg);
                }
                snprintf(tail, sizeof(tail), "%s", next_tail);
            }
            if (slash == ancestor) {
                slash[1] = '\0';
                if (realpath(ancestor, ancestor_real) != NULL) {
                    found = true;
                }
                break;
            }
            *slash = '\0';
        }
        if (!found) {
            set_err(err_buf, err_cap, "cannot resolve path ancestor");
            return -1;
        }
        if (tail[0] == '\0') {
            snprintf(resolved, sizeof(resolved), "%s", ancestor_real);
        } else if (strcmp(ancestor_real, "/") == 0) {
            if (snprintf(resolved, sizeof(resolved), "/%s", tail) >= (int)sizeof(resolved)) {
                set_err(err_buf, err_cap, "path too long");
                return -1;
            }
        } else {
            if (snprintf(resolved, sizeof(resolved), "%s/%s", ancestor_real, tail) >=
                (int)sizeof(resolved)) {
                set_err(err_buf, err_cap, "path too long");
                return -1;
            }
        }
    }

    char   extra_real[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t extra_n = canonicalize_extra_dirs(extra_writable_dirs, extra_writable_dir_count, extra_real);

    bool in_workspace = coding_path_is_within(root_real, resolved);
    bool in_extra = false;
    for (size_t i = 0; i < extra_n; i++) {
        if (coding_path_is_within(extra_real[i], resolved)) {
            in_extra = true;
            break;
        }
    }

    if (for_write) {
        if (!in_workspace && !in_extra) {
            set_err(err_buf, err_cap, "write path escapes workspace_root");
            return -1;
        }
        if (!allow_protected_git_write) {
            bool protected_git = is_protected_git_path(root_real, resolved);
            if (!protected_git) {
                for (size_t i = 0; i < extra_n; i++) {
                    if (is_protected_git_path(extra_real[i], resolved)) {
                        protected_git = true;
                        break;
                    }
                }
            }
            if (protected_git) {
                set_err(err_buf, err_cap, "write to protected .git metadata is blocked");
                return -1;
            }
        }
    } else if (!allow_outside_read && !in_workspace && !in_extra) {
        set_err(err_buf, err_cap, "read path escapes workspace_root");
        return -1;
    }

    if (strlen(resolved) >= out_cap) {
        set_err(err_buf, err_cap, "resolved path exceeds buffer capacity");
        return -1;
    }
    snprintf(out_path, out_cap, "%s", resolved);
    return 0;
}

int
coding_resolve_path(const char* workspace_root,
                    const char* input_path,
                    bool        for_write,
                    bool        allow_outside_read,
                    bool        allow_protected_git_write,
                    char*       out_path,
                    size_t      out_cap,
                    char*       err_buf,
                    size_t      err_cap)
{
    return coding_resolve_path_ex(workspace_root,
                                  NULL,
                                  0,
                                  input_path,
                                  for_write,
                                  allow_outside_read,
                                  allow_protected_git_write,
                                  out_path,
                                  out_cap,
                                  err_buf,
                                  err_cap);
}

static pthread_once_t s_bwrap_once = PTHREAD_ONCE_INIT;
static bool           s_bwrap_ok = false;

static void
probe_bwrap_once(void)
{
    pid_t pid = fork();
    if (pid < 0) {
        s_bwrap_ok = false;
        return;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        char* const argv[] = {
            (char*)"bwrap",
            (char*)"--ro-bind",
            (char*)"/",
            (char*)"/",
            (char*)"--",
            (char*)"/bin/true",
            NULL,
        };
        execvp("bwrap", argv);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        s_bwrap_ok = true;
    } else {
        s_bwrap_ok = false;
    }
}

bool
coding_bwrap_available(void)
{
    pthread_once(&s_bwrap_once, probe_bwrap_once);
    return s_bwrap_ok;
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

    char root_real[PATH_MAX];
    const char* raw_root = (workspace_root && workspace_root[0]) ? workspace_root : ".";
    if (!realpath(raw_root, root_real)) {
        out_res->stderr_buf = strdup("invalid workspace_root");
        out_res->stdout_buf = strdup("");
        return -1;
    }

    char   extra_real[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t extra_n = canonicalize_extra_dirs(extra_writable_dirs, extra_writable_dir_count, extra_real);

    char eff_cwd[PATH_MAX];
    char err_buf[256] = {0};
    if (cwd && cwd[0]) {
        bool allow_outside = (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
        if (coding_resolve_path_ex(root_real,
                                   extra_writable_dirs,
                                   extra_writable_dir_count,
                                   cwd,
                                   false,
                                   allow_outside,
                                   false,
                                   eff_cwd,
                                   sizeof(eff_cwd),
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
            out_res->stderr_buf = strdup(err_buf[0] ? err_buf : "invalid cwd");
            out_res->stdout_buf = strdup("");
            return -1;
        }
    } else {
        snprintf(eff_cwd, sizeof(eff_cwd), "%s", root_real);
    }

    char git_hooks_path[PATH_MAX + 32];
    char git_config_path[PATH_MAX + 32];
    bool has_git_hooks = false;
    bool has_git_config = false;
    struct stat gst;
    if (snprintf(git_hooks_path, sizeof(git_hooks_path), "%s/.git/hooks", root_real) <
            (int)sizeof(git_hooks_path) &&
        stat(git_hooks_path, &gst) == 0 && S_ISDIR(gst.st_mode)) {
        has_git_hooks = true;
    }
    if (snprintf(git_config_path, sizeof(git_config_path), "%s/.git/config", root_real) <
            (int)sizeof(git_config_path) &&
        stat(git_config_path, &gst) == 0 && S_ISREG(gst.st_mode)) {
        has_git_config = true;
    }

    if (timeout_ms <= 0) {
        timeout_ms = CODING_SHELL_DEFAULT_TIMEOUT_MS;
    }
    if (timeout_ms > CODING_SHELL_MAX_TIMEOUT_MS) {
        timeout_ms = CODING_SHELL_MAX_TIMEOUT_MS;
    }

    bool use_bwrap = (sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) && coding_bwrap_available();
    if (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS) {
        snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "danger-full-access");
    } else if (use_bwrap) {
        snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "bwrap");
    } else {
        snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "direct");
    }

    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        if (out_pipe[0] >= 0) {
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        if (err_pipe[0] >= 0) {
            close(err_pipe[0]);
            close(err_pipe[1]);
        }
        out_res->stdout_buf = strdup("");
        out_res->stderr_buf = strdup("failed to create pipes");
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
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

        if (use_bwrap) {
            const char* argv[64];
            int         idx = 0;
            argv[idx++] = "bwrap";
            argv[idx++] = "--die-with-parent";
            argv[idx++] = "--new-session";
            argv[idx++] = "--ro-bind";
            argv[idx++] = "/";
            argv[idx++] = "/";
            argv[idx++] = "--dev";
            argv[idx++] = "/dev";
            argv[idx++] = "--proc";
            argv[idx++] = "/proc";
            argv[idx++] = "--tmpfs";
            argv[idx++] = "/tmp";
            if (!allow_network) {
                argv[idx++] = "--unshare-net";
            }
            if (sandbox_mode == AI_SANDBOX_WORKSPACE_WRITE) {
                argv[idx++] = "--bind";
                argv[idx++] = root_real;
                argv[idx++] = root_real;
                for (size_t i = 0; i < extra_n && idx + 3 < 56; i++) {
                    argv[idx++] = "--bind";
                    argv[idx++] = extra_real[i];
                    argv[idx++] = extra_real[i];
                }
                if (has_git_hooks && idx + 3 < 59) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_hooks_path;
                    argv[idx++] = git_hooks_path;
                }
                if (has_git_config && idx + 3 < 59) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_config_path;
                    argv[idx++] = git_config_path;
                }
            } else {
                if (strncmp(root_real, "/tmp/", 5) == 0 || strcmp(root_real, "/tmp") == 0) {
                    /* Preserve read-only access to workspaces under /tmp after --tmpfs /tmp */
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = root_real;
                    argv[idx++] = root_real;
                }
                for (size_t i = 0; i < extra_n && idx + 3 < 59; i++) {
                    if (strncmp(extra_real[i], "/tmp/", 5) == 0 ||
                        strcmp(extra_real[i], "/tmp") == 0) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = extra_real[i];
                        argv[idx++] = extra_real[i];
                    }
                }
            }
            argv[idx++] = "--chdir";
            argv[idx++] = eff_cwd;
            argv[idx++] = "--";
            argv[idx++] = "/bin/sh";
            argv[idx++] = "-c";
            argv[idx++] = command;
            argv[idx] = NULL;
            execvp("bwrap", (char* const*)argv);
            _exit(127);
        }

        if (chdir(eff_cwd) != 0) {
            _exit(126);
        }
        execl("/bin/sh", "sh", "-c", command, (char*)NULL);
        _exit(127);
    }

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
                killed = true;
            }
            break;
        }
        if (monotonic_ms() >= deadline) {
            out_res->timed_out = true;
            if (!killed) {
                (void)kill(-pid, SIGKILL);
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
        for (int i = 0; i < 40; i++) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid || w < 0) {
                break;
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

static bool
command_has_shell_chaining(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    return strpbrk(command, ";|`\n><") != NULL || strstr(command, "&&") != NULL ||
           strstr(command, "||") != NULL || strstr(command, "$(") != NULL;
}

static void
extract_command_prefix(const char* command, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!command) {
        return;
    }
    while (*command && isspace((unsigned char)*command)) {
        command++;
    }
    size_t pos = 0;
    int    tokens = 0;
    const char* p = command;
    while (*p && tokens < 2 && pos + 2 < cap) {
        if (*p == '|' || *p == '&' || *p == ';') {
            break;
        }
        if (isspace((unsigned char)*p)) {
            if (tokens == 1) {
                break;
            }
            while (*p && isspace((unsigned char)*p)) {
                p++;
            }
            if (!*p || *p == '|' || *p == '&' || *p == ';') {
                break;
            }
            if (pos > 0 && pos + 1 < cap) {
                out[pos++] = ' ';
            }
            tokens++;
            continue;
        }
        out[pos++] = *p++;
    }
    out[pos] = '\0';
}

static bool
is_dangerous_command(const char* command)
{
    if (!command) {
        return false;
    }
    static const char* const k_danger[] = {
        "rm -rf",
        "rm -fr",
        "sudo ",
        "chmod 777",
        "git push",
        "git reset --hard",
        "git clean -fd",
        "curl ",
        "wget ",
        "ssh ",
        "scp ",
        "dd ",
        "mkfs",
        ":(){",
    };
    for (size_t i = 0; i < sizeof(k_danger) / sizeof(k_danger[0]); i++) {
        if (strcasestr(command, k_danger[i]) != NULL) {
            return true;
        }
    }
    return false;
}

static bool
is_safe_readonly_command(const char* command)
{
    if (!command || !command[0]) {
        return false;
    }
    /* Reject shell chaining / redirections as safe read-only. */
    if (strpbrk(command, ";|><`$") != NULL || strstr(command, "&&") != NULL ||
        strstr(command, "||") != NULL) {
        return false;
    }
    while (*command && isspace((unsigned char)*command)) {
        command++;
    }
    static const char* const k_safe_prefixes[] = {
        "ls",         "pwd",       "cat ",      "head ",      "tail ",
        "wc ",        "rg ",       "grep ",     "find ",      "echo ",
        "uname",      "which ",    "git status", "git diff",  "git log",
        "git branch", "git show",  "git rev-parse", "tree",   "stat ",
        "file ",
    };
    for (size_t i = 0; i < sizeof(k_safe_prefixes) / sizeof(k_safe_prefixes[0]); i++) {
        size_t len = strlen(k_safe_prefixes[i]);
        if (strncmp(command, k_safe_prefixes[i], len) == 0) {
            if (k_safe_prefixes[i][len - 1] == ' ' || command[len] == '\0' ||
                isspace((unsigned char)command[len])) {
                return true;
            }
        }
    }
    return false;
}

static pthread_mutex_t       s_exec_rules_lock = PTHREAD_MUTEX_INITIALIZER;
static ai_exec_policy_rule_t s_exec_rules[AI_MAX_EXEC_POLICY_RULES];
static size_t                s_exec_rules_count = 0;

void
coding_exec_policy_set_rules(const ai_exec_policy_rule_t* rules, size_t count)
{
    pthread_mutex_lock(&s_exec_rules_lock);
    s_exec_rules_count = 0;
    if (rules && count > 0) {
        size_t n = count < AI_MAX_EXEC_POLICY_RULES ? count : AI_MAX_EXEC_POLICY_RULES;
        for (size_t i = 0; i < n; i++) {
            if (rules[i].prefix[0] && rules[i].action != AI_EXEC_RULE_NONE) {
                s_exec_rules[s_exec_rules_count++] = rules[i];
            }
        }
    }
    pthread_mutex_unlock(&s_exec_rules_lock);
}

void
coding_exec_policy_clear_rules(void)
{
    pthread_mutex_lock(&s_exec_rules_lock);
    s_exec_rules_count = 0;
    pthread_mutex_unlock(&s_exec_rules_lock);
}

size_t
coding_exec_policy_get_rules(ai_exec_policy_rule_t* out, size_t max_rules)
{
    if (!out || max_rules == 0) {
        return 0;
    }
    pthread_mutex_lock(&s_exec_rules_lock);
    size_t n = s_exec_rules_count < max_rules ? s_exec_rules_count : max_rules;
    if (n > 0) {
        memcpy(out, s_exec_rules, n * sizeof(ai_exec_policy_rule_t));
    }
    pthread_mutex_unlock(&s_exec_rules_lock);
    return n;
}

ai_exec_rule_action_t
coding_exec_policy_match_rule(const char* command)
{
    if (!command || !command[0]) {
        return AI_EXEC_RULE_NONE;
    }
    while (*command && isspace((unsigned char)*command)) {
        command++;
    }
    ai_exec_rule_action_t best_action = AI_EXEC_RULE_NONE;
    size_t                best_len = 0;
    pthread_mutex_lock(&s_exec_rules_lock);
    for (size_t i = 0; i < s_exec_rules_count; i++) {
        const char* pfx = s_exec_rules[i].prefix;
        size_t      plen = strlen(pfx);
        if (plen == 0) {
            continue;
        }
        if (strncmp(command, pfx, plen) == 0 &&
            (command[plen] == '\0' || isspace((unsigned char)command[plen]))) {
            ai_exec_rule_action_t act = s_exec_rules[i].action;
            if (act > best_action || (act == best_action && plen > best_len)) {
                best_action = act;
                best_len = plen;
            }
        }
    }
    pthread_mutex_unlock(&s_exec_rules_lock);
    return best_action;
}

bool
coding_exec_policy_needs_approval(const char*                  tool_name,
                                  const csilk_json_t*          args,
                                  ai_sandbox_mode_t            sandbox_mode,
                                  ai_approval_policy_t         policy,
                                  ai_approval_session_cache_t* cache,
                                  char*                        out_prefix_key,
                                  size_t                       key_cap,
                                  char*                        out_reason,
                                  size_t                       reason_cap)
{
    if (out_prefix_key && key_cap > 0) {
        out_prefix_key[0] = '\0';
    }
    if (out_reason && reason_cap > 0) {
        out_reason[0] = '\0';
    }
    if (!tool_name || !tool_name[0]) {
        return false;
    }

    if (strcmp(tool_name, "read_file") == 0 || strcmp(tool_name, "list_dir") == 0 ||
        strcmp(tool_name, "search_files") == 0 || strcmp(tool_name, "find_files") == 0 ||
        strcmp(tool_name, "update_plan") == 0) {
        return false;
    }

    if (strcmp(tool_name, "apply_patch") == 0) {
        if (out_prefix_key && key_cap > 0) {
            snprintf(out_prefix_key, key_cap, "apply_patch");
        }
        if (sandbox_mode == AI_SANDBOX_READ_ONLY) {
            return false; /* tool itself returns explicit read-only sandbox error */
        }
        if (policy == AI_APPROVAL_NEVER || policy == AI_APPROVAL_ON_FAILURE) {
            return false;
        }
        if (cache && ai_approval_session_cache_contains(cache, "apply_patch")) {
            return false;
        }
        if (out_reason && reason_cap > 0) {
            snprintf(out_reason, reason_cap, "Modify workspace file via apply_patch");
        }
        return true;
    }

    if (strcmp(tool_name, "shell_exec") == 0) {
        const char* cmd = args ? csilk_json_get_string(args, "command") : NULL;
        bool        allow_net = args ? (csilk_json_get_bool(args, "allow_network") != 0) : false;
        bool        chained = command_has_shell_chaining(cmd);
        char        prefix[96] = {0};
        if (!chained) {
            extract_command_prefix(cmd, prefix, sizeof(prefix));
            if (out_prefix_key && key_cap > 0) {
                snprintf(out_prefix_key, key_cap, "shell:%s", prefix[0] ? prefix : "cmd");
            }
        } else if (out_prefix_key && key_cap > 0) {
            /* Never cache or match a 2-token session prefix for chained/redirected commands */
            out_prefix_key[0] = '\0';
        }

        ai_exec_rule_action_t ract = coding_exec_policy_match_rule(cmd);
        if (ract == AI_EXEC_RULE_FORBID) {
            if (out_reason && reason_cap > 0) {
                snprintf(out_reason, reason_cap, "Command forbidden by exec_policy rule");
            }
            return true;
        }

        if (policy == AI_APPROVAL_NEVER) {
            return false;
        }

        if (ract == AI_EXEC_RULE_PROMPT) {
            if (out_reason && reason_cap > 0) {
                snprintf(out_reason, reason_cap, "Approval required by exec_policy rule");
            }
            return true;
        }

        bool dangerous = allow_net || is_dangerous_command(cmd);
        if (dangerous) {
            if (out_reason && reason_cap > 0) {
                snprintf(out_reason,
                         reason_cap,
                         allow_net ? "Shell command requests network access"
                                   : "Potentially destructive or networked shell command");
            }
            return true;
        }

        if (ract == AI_EXEC_RULE_ALLOW && !chained) {
            return false;
        }

        bool safe_ro = is_safe_readonly_command(cmd);
        if (safe_ro && policy != AI_APPROVAL_UNTRUSTED) {
            return false;
        }

        if (policy == AI_APPROVAL_ON_FAILURE) {
            return false;
        }

        if (!chained && cache && out_prefix_key && out_prefix_key[0] &&
            ai_approval_session_cache_contains(cache, out_prefix_key)) {
            return false;
        }

        if (out_reason && reason_cap > 0) {
            snprintf(out_reason,
                     reason_cap,
                     safe_ro ? "Untrusted approval policy requires confirmation"
                             : "Execute mutating shell command");
        }
        return true;
    }

    return false;
}

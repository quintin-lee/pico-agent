#include "services/ai/coding/sandbox/coding_sandbox_priv.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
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

#ifdef __linux__
#include <sys/resource.h>
#endif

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
    size_t extra_n = coding_sandbox_canonicalize_extra_dirs(extra_writable_dirs, extra_writable_dir_count, extra_real);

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

    char git_dir_root[PATH_MAX];
    char git_common_root[PATH_MAX];
    char git_hooks_path[PATH_MAX + 32];
    char git_config_path[PATH_MAX + 32];
    char git_head_path[PATH_MAX + 32];
    char git_file_path[PATH_MAX + 16];
    char git_common_hooks[PATH_MAX + 32];
    char git_common_config[PATH_MAX + 32];
    bool has_git_hooks = false;
    bool has_git_config = false;
    bool has_git_head = false;
    bool has_git_file = false;
    bool has_common_hooks = false;
    bool has_common_config = false;
    struct stat gst;
    if (snprintf(git_file_path, sizeof(git_file_path), "%s/.git", root_real) <
            (int)sizeof(git_file_path) &&
        stat(git_file_path, &gst) == 0 && S_ISREG(gst.st_mode)) {
        has_git_file = true;
    }
    if (coding_sandbox_resolve_git_dir_for_root(
            root_real, git_dir_root, sizeof(git_dir_root), git_common_root, sizeof(git_common_root))) {
        if (snprintf(git_hooks_path, sizeof(git_hooks_path), "%s/hooks", git_dir_root) <
                (int)sizeof(git_hooks_path) &&
            stat(git_hooks_path, &gst) == 0 && S_ISDIR(gst.st_mode)) {
            has_git_hooks = true;
        }
        if (snprintf(git_config_path, sizeof(git_config_path), "%s/config", git_dir_root) <
                (int)sizeof(git_config_path) &&
            stat(git_config_path, &gst) == 0 && S_ISREG(gst.st_mode)) {
            has_git_config = true;
        }
        if (snprintf(git_head_path, sizeof(git_head_path), "%s/HEAD", git_dir_root) <
                (int)sizeof(git_head_path) &&
            stat(git_head_path, &gst) == 0 && S_ISREG(gst.st_mode)) {
            has_git_head = true;
        }
        if (git_common_root[0]) {
            if (snprintf(git_common_hooks, sizeof(git_common_hooks), "%s/hooks", git_common_root) <
                    (int)sizeof(git_common_hooks) &&
                stat(git_common_hooks, &gst) == 0 && S_ISDIR(gst.st_mode)) {
                has_common_hooks = true;
            }
            if (snprintf(git_common_config, sizeof(git_common_config), "%s/config", git_common_root) <
                    (int)sizeof(git_common_config) &&
                stat(git_common_config, &gst) == 0 && S_ISREG(gst.st_mode)) {
                has_common_config = true;
            }
        }
    }

    if (timeout_ms <= 0) {
        timeout_ms = CODING_SHELL_DEFAULT_TIMEOUT_MS;
    }
    if (timeout_ms > CODING_SHELL_MAX_TIMEOUT_MS) {
        timeout_ms = CODING_SHELL_MAX_TIMEOUT_MS;
    }

    const char* forced_backend = getenv("PICO_AGENT_SANDBOX_BACKEND");
    bool        use_bwrap = false;
    bool        use_landlock = false;
    if (sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
        if (forced_backend && strcasecmp(forced_backend, "landlock") == 0) {
            use_landlock = coding_landlock_available();
        } else if (forced_backend && strcasecmp(forced_backend, "direct") == 0) {
            use_bwrap = false;
            use_landlock = false;
        } else {
            use_bwrap = coding_bwrap_available();
            use_landlock = !use_bwrap && coding_landlock_available();
        }
    }
    bool use_unshare_pid = use_bwrap && coding_bwrap_unshare_pid_available();
    bool use_cap_drop = use_bwrap && coding_bwrap_cap_drop_available();
    if (sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS && !use_bwrap && !use_landlock) {
        const char* strict_sb = getenv("PICO_AGENT_SANDBOX_STRICT");
        if (strict_sb && strcmp(strict_sb, "1") == 0) {
            snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "unavailable");
            out_res->exit_code = -1;
            out_res->stdout_buf = strdup("");
            out_res->stderr_buf = strdup(
                "sandbox backend unavailable (PICO_AGENT_SANDBOX_STRICT=1 refuses unsandboxed execution)");
            return -1;
        }
    }
    if (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS) {
        snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "danger-full-access");
    } else if (use_bwrap) {
        snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "bwrap");
    } else if (use_landlock) {
        snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "landlock");
    } else {
        snprintf(out_res->sandbox_backend, sizeof(out_res->sandbox_backend), "direct");
    }

    char extra_git_hooks[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char extra_git_config[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    bool extra_has_hooks[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    bool extra_has_config[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    char root_pico_dir[PATH_MAX + 32];
    char root_codex_dir[PATH_MAX + 32];
    char root_agents_dir[PATH_MAX + 32];
    bool has_root_pico = (snprintf(root_pico_dir, sizeof(root_pico_dir), "%s/.pico-agent", root_real) <
                              (int)sizeof(root_pico_dir) &&
                          stat(root_pico_dir, &gst) == 0 && S_ISDIR(gst.st_mode));
    bool has_root_codex = (snprintf(root_codex_dir, sizeof(root_codex_dir), "%s/.codex", root_real) <
                               (int)sizeof(root_codex_dir) &&
                           stat(root_codex_dir, &gst) == 0 && S_ISDIR(gst.st_mode));
    bool has_root_agents = (snprintf(root_agents_dir, sizeof(root_agents_dir), "%s/.agents", root_real) <
                                (int)sizeof(root_agents_dir) &&
                            stat(root_agents_dir, &gst) == 0 && S_ISDIR(gst.st_mode));
    char extra_pico_dir[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char extra_codex_dir[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char extra_agents_dir[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    bool extra_has_pico[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    bool extra_has_codex[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    bool extra_has_agents[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    for (size_t i = 0; i < extra_n; i++) {
        struct stat egst;
        char        egdir[PATH_MAX];
        char        egcommon[PATH_MAX];
        if (coding_sandbox_resolve_git_dir_for_root(
                extra_real[i], egdir, sizeof(egdir), egcommon, sizeof(egcommon))) {
            if (snprintf(extra_git_hooks[i], sizeof(extra_git_hooks[i]), "%s/hooks", egdir) <
                    (int)sizeof(extra_git_hooks[i]) &&
                stat(extra_git_hooks[i], &egst) == 0 && S_ISDIR(egst.st_mode)) {
                extra_has_hooks[i] = true;
            }
            if (snprintf(extra_git_config[i], sizeof(extra_git_config[i]), "%s/config", egdir) <
                    (int)sizeof(extra_git_config[i]) &&
                stat(extra_git_config[i], &egst) == 0 && S_ISREG(egst.st_mode)) {
                extra_has_config[i] = true;
            }
        }
        if (snprintf(extra_pico_dir[i], sizeof(extra_pico_dir[i]), "%s/.pico-agent", extra_real[i]) <
                (int)sizeof(extra_pico_dir[i]) &&
            stat(extra_pico_dir[i], &egst) == 0 && S_ISDIR(egst.st_mode)) {
            extra_has_pico[i] = true;
        }
        if (snprintf(extra_codex_dir[i], sizeof(extra_codex_dir[i]), "%s/.codex", extra_real[i]) <
                (int)sizeof(extra_codex_dir[i]) &&
            stat(extra_codex_dir[i], &egst) == 0 && S_ISDIR(egst.st_mode)) {
            extra_has_codex[i] = true;
        }
        if (snprintf(extra_agents_dir[i], sizeof(extra_agents_dir[i]), "%s/.agents", extra_real[i]) <
                (int)sizeof(extra_agents_dir[i]) &&
            stat(extra_agents_dir[i], &egst) == 0 && S_ISDIR(egst.st_mode)) {
            extra_has_agents[i] = true;
        }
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

    char** child_env = coding_shell_build_child_env(sandbox_mode);
    pid_t  pid = fork();
    if (pid < 0) {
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

#ifdef __linux__
        if (sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
            struct rlimit rl = {0, 0};
            (void)setrlimit(RLIMIT_CORE, &rl);
        }
#endif
        if (use_bwrap) {
            const char* argv[224];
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
            if (use_unshare_pid) {
                argv[idx++] = "--unshare-pid";
            }
            if (use_cap_drop) {
                argv[idx++] = "--cap-drop";
                argv[idx++] = "ALL";
            }
            if (!allow_network) {
                argv[idx++] = "--unshare-net";
            }
            if (sandbox_mode == AI_SANDBOX_WORKSPACE_WRITE) {
                argv[idx++] = "--bind";
                argv[idx++] = root_real;
                argv[idx++] = root_real;
                for (size_t i = 0; i < extra_n && idx + 3 < 160; i++) {
                    argv[idx++] = "--bind";
                    argv[idx++] = extra_real[i];
                    argv[idx++] = extra_real[i];
                }
                if (has_git_file && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_file_path;
                    argv[idx++] = git_file_path;
                }
                if (has_git_hooks && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_hooks_path;
                    argv[idx++] = git_hooks_path;
                }
                if (has_git_config && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_config_path;
                    argv[idx++] = git_config_path;
                }
                if (has_git_head && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_head_path;
                    argv[idx++] = git_head_path;
                }
                if (has_common_hooks && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_common_hooks;
                    argv[idx++] = git_common_hooks;
                }
                if (has_common_config && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_common_config;
                    argv[idx++] = git_common_config;
                }
                if (has_root_pico && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = root_pico_dir;
                    argv[idx++] = root_pico_dir;
                }
                if (has_root_codex && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = root_codex_dir;
                    argv[idx++] = root_codex_dir;
                }
                if (has_root_agents && idx + 3 < 180) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = root_agents_dir;
                    argv[idx++] = root_agents_dir;
                }
                for (size_t i = 0; i < extra_n && idx + 15 < 210; i++) {
                    if (extra_has_hooks[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = extra_git_hooks[i];
                        argv[idx++] = extra_git_hooks[i];
                    }
                    if (extra_has_config[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = extra_git_config[i];
                        argv[idx++] = extra_git_config[i];
                    }
                    if (extra_has_pico[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = extra_pico_dir[i];
                        argv[idx++] = extra_pico_dir[i];
                    }
                    if (extra_has_codex[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = extra_codex_dir[i];
                        argv[idx++] = extra_codex_dir[i];
                    }
                    if (extra_has_agents[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = extra_agents_dir[i];
                        argv[idx++] = extra_agents_dir[i];
                    }
                }
            } else {
                if (strncmp(root_real, "/tmp/", 5) == 0 || strcmp(root_real, "/tmp") == 0) {
                    /* Preserve read-only access to workspaces under /tmp after --tmpfs /tmp */
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = root_real;
                    argv[idx++] = root_real;
                }
                for (size_t i = 0; i < extra_n && idx + 3 < 180; i++) {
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
            execvpe("bwrap", (char* const*)argv, child_env);
            _exit(127);
        }

        if (use_landlock) {
            const char* extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
            for (size_t i = 0; i < extra_n; i++) {
                extra_ptrs[i] = extra_real[i];
            }
            if (!coding_landlock_apply_ex(
                    root_real, extra_ptrs, extra_n, sandbox_mode, false, allow_network)) {
                _exit(125);
            }
        }
        if (chdir(eff_cwd) != 0) {
            _exit(126);
        }
        {
            char* const sh_argv[] = {(char*)"sh", (char*)"-c", (char*)command, NULL};
            execve("/bin/sh", sh_argv, child_env);
        }
        _exit(127);
    }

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

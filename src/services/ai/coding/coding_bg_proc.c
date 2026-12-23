#include "services/ai/coding/coding_bg_proc.h"
#include "services/ai/coding/coding_sandbox.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define BG_MAX_PROCS     8
#define BG_BUF_CAP       (128 * 1024)
#define BG_WAIT_DEFAULT  500
#define BG_WAIT_MAX      10000

typedef struct {
    bool    used;
    bool    running;
    bool    is_pty;
    char    proc_id[32];
    pid_t   pid;
    int     in_fd;
    int     out_fd;
    char    command[256];
    char    cwd[PATH_MAX];
    int     exit_code;
    int64_t started_at;
    char*   buf;
    size_t  buf_len;
    size_t  read_cursor;
    size_t  total_output_bytes;
} bg_slot_t;

static pthread_mutex_t s_bg_lock = PTHREAD_MUTEX_INITIALIZER;
static bg_slot_t       s_slots[BG_MAX_PROCS];
static unsigned        s_seq = 0;

static void
set_err(char* buf, size_t cap, const char* msg)
{
    if (buf && cap > 0) {
        snprintf(buf, cap, "%s", msg ? msg : "error");
    }
}

static int64_t
mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static void
set_nb_cloexec(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    int fdfl = fcntl(fd, F_GETFD, 0);
    if (fdfl >= 0) {
        (void)fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
    }
}

static void
slot_append_locked(bg_slot_t* s, const char* data, size_t len)
{
    if (!s || !s->buf || !data || len == 0) {
        return;
    }
    s->total_output_bytes += len;
    if (len >= BG_BUF_CAP) {
        data += (len - BG_BUF_CAP);
        len = BG_BUF_CAP;
        s->buf_len = 0;
        s->read_cursor = 0;
    } else if (s->buf_len + len > BG_BUF_CAP) {
        size_t drop = (s->buf_len + len) - BG_BUF_CAP;
        if (drop >= s->buf_len) {
            s->buf_len = 0;
            s->read_cursor = 0;
        } else {
            memmove(s->buf, s->buf + drop, s->buf_len - drop);
            s->buf_len -= drop;
            s->read_cursor = (s->read_cursor > drop) ? (s->read_cursor - drop) : 0;
        }
    }
    memcpy(s->buf + s->buf_len, data, len);
    s->buf_len += len;
}

static void
slot_drain_locked(bg_slot_t* s)
{
    if (!s || s->out_fd < 0) {
        return;
    }
    char tmp[4096];
    for (;;) {
        ssize_t n = read(s->out_fd, tmp, sizeof(tmp));
        if (n > 0 && (size_t)n <= sizeof(tmp)) {
            slot_append_locked(s, tmp, (size_t)n);
        } else if (n == 0) {
            if (s->out_fd != s->in_fd) {
                close(s->out_fd);
            }
            s->out_fd = -1;
            break;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EIO && s->is_pty) {
                /* Linux PTY returns EIO once the slave side closes */
                if (s->out_fd != s->in_fd) {
                    close(s->out_fd);
                }
                s->out_fd = -1;
                break;
            }
            if (s->out_fd != s->in_fd) {
                close(s->out_fd);
            }
            s->out_fd = -1;
            break;
        }
    }
}

static void
slot_reap_locked(bg_slot_t* s)
{
    if (!s || !s->running || s->pid <= 0) {
        return;
    }
    int   st = 0;
    pid_t w = waitpid(s->pid, &st, WNOHANG);
    if (w == s->pid) {
        s->running = false;
        if (WIFEXITED(st)) {
            s->exit_code = WEXITSTATUS(st);
        } else if (WIFSIGNALED(st)) {
            s->exit_code = 128 + WTERMSIG(st);
        } else {
            s->exit_code = -1;
        }
        if (s->in_fd >= 0) {
            if (s->in_fd != s->out_fd) {
                close(s->in_fd);
            }
            s->in_fd = -1;
        }
    }
}

static char*
slot_consume_locked(bg_slot_t* s)
{
    if (!s || !s->buf || s->read_cursor >= s->buf_len) {
        return strdup("");
    }
    size_t n = s->buf_len - s->read_cursor;
    char*  out = (char*)malloc(n + 1);
    if (!out) {
        return strdup("");
    }
    memcpy(out, s->buf + s->read_cursor, n);
    out[n] = '\0';
    s->read_cursor = s->buf_len;
    return out;
}

static bg_slot_t*
find_slot_locked(const char* proc_id)
{
    if (!proc_id || !proc_id[0]) {
        return NULL;
    }
    for (size_t i = 0; i < BG_MAX_PROCS; i++) {
        if (s_slots[i].used && strcmp(s_slots[i].proc_id, proc_id) == 0) {
            return &s_slots[i];
        }
    }
    return NULL;
}

static void
slot_free_locked(bg_slot_t* s)
{
    if (s->out_fd >= 0 && s->out_fd != s->in_fd) {
        close(s->out_fd);
    }
    if (s->in_fd >= 0) {
        close(s->in_fd);
    }
    s->in_fd = -1;
    s->out_fd = -1;
    free(s->buf);
    memset(s, 0, sizeof(*s));
    s->in_fd = -1;
    s->out_fd = -1;
}

int
coding_bg_proc_start_pty(const char*        workspace_root,
                         const char* const* extra_dirs,
                         size_t             extra_cnt,
                         const char*        cwd,
                         const char*        command,
                         ai_sandbox_mode_t  sandbox_mode,
                         bool               allow_network,
                         bool               use_pty,
                         int                pty_cols,
                         int                pty_rows,
                         int                wait_ms,
                         char*              out_proc_id,
                         size_t             id_cap,
                         char**             out_initial_output,
                         bool*              out_running,
                         int*               out_exit_code,
                         char*              err_buf,
                         size_t             err_cap)
{
    if (out_initial_output) {
        *out_initial_output = NULL;
    }
    if (out_running) {
        *out_running = false;
    }
    if (out_exit_code) {
        *out_exit_code = -1;
    }
    if (!command || !command[0]) {
        set_err(err_buf, err_cap, "command is required");
        return -1;
    }

    char        root_real[PATH_MAX];
    const char* raw_root = (workspace_root && workspace_root[0]) ? workspace_root : ".";
    if (!realpath(raw_root, root_real)) {
        set_err(err_buf, err_cap, "invalid workspace_root");
        return -1;
    }

    char   extra_real[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t extra_n = 0;
    if (extra_dirs) {
        for (size_t i = 0; i < extra_cnt && extra_n < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
            if (!extra_dirs[i] || !extra_dirs[i][0]) {
                continue;
            }
            char r[PATH_MAX];
            if (realpath(extra_dirs[i], r) != NULL) {
                snprintf(extra_real[extra_n++], PATH_MAX, "%s", r);
            }
        }
    }

    char eff_cwd[PATH_MAX];
    if (cwd && cwd[0]) {
        bool allow_out = (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
        if (coding_resolve_path_ex(root_real,
                                   extra_dirs,
                                   extra_cnt,
                                   cwd,
                                   false,
                                   allow_out,
                                   false,
                                   eff_cwd,
                                   sizeof(eff_cwd),
                                   err_buf,
                                   err_cap) != 0) {
            return -1;
        }
    } else {
        snprintf(eff_cwd, sizeof(eff_cwd), "%s", root_real);
    }

    char        git_dir_root[PATH_MAX];
    char        git_common_root[PATH_MAX];
    char        git_hooks_path[PATH_MAX + 32];
    char        git_config_path[PATH_MAX + 32];
    char        git_common_hooks[PATH_MAX + 32];
    char        git_common_config[PATH_MAX + 32];
    char        root_pico_dir[PATH_MAX + 32];
    char        root_codex_dir[PATH_MAX + 32];
    char        root_agents_dir[PATH_MAX + 32];
    struct stat gst;
    bool        has_git_hooks = false;
    bool        has_git_config = false;
    bool        has_common_hooks = false;
    bool        has_common_config = false;
    if (coding_resolve_git_dirs(
            root_real, git_dir_root, sizeof(git_dir_root), git_common_root, sizeof(git_common_root))) {
        has_git_hooks = snprintf(git_hooks_path, sizeof(git_hooks_path), "%s/hooks", git_dir_root) <
                            (int)sizeof(git_hooks_path) &&
                        stat(git_hooks_path, &gst) == 0 && S_ISDIR(gst.st_mode);
        has_git_config = snprintf(git_config_path, sizeof(git_config_path), "%s/config", git_dir_root) <
                             (int)sizeof(git_config_path) &&
                         stat(git_config_path, &gst) == 0 && S_ISREG(gst.st_mode);
        if (git_common_root[0]) {
            has_common_hooks =
                snprintf(git_common_hooks, sizeof(git_common_hooks), "%s/hooks", git_common_root) <
                    (int)sizeof(git_common_hooks) &&
                stat(git_common_hooks, &gst) == 0 && S_ISDIR(gst.st_mode);
            has_common_config =
                snprintf(git_common_config, sizeof(git_common_config), "%s/config", git_common_root) <
                    (int)sizeof(git_common_config) &&
                stat(git_common_config, &gst) == 0 && S_ISREG(gst.st_mode);
        }
    }
    bool has_root_pico =
        snprintf(root_pico_dir, sizeof(root_pico_dir), "%s/.pico-agent", root_real) <
            (int)sizeof(root_pico_dir) &&
        stat(root_pico_dir, &gst) == 0 && S_ISDIR(gst.st_mode);
    bool has_root_codex =
        snprintf(root_codex_dir, sizeof(root_codex_dir), "%s/.codex", root_real) <
            (int)sizeof(root_codex_dir) &&
        stat(root_codex_dir, &gst) == 0 && S_ISDIR(gst.st_mode);
    bool has_root_agents =
        snprintf(root_agents_dir, sizeof(root_agents_dir), "%s/.agents", root_real) <
            (int)sizeof(root_agents_dir) &&
        stat(root_agents_dir, &gst) == 0 && S_ISDIR(gst.st_mode);

    char extra_git_hooks[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char extra_git_config[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char extra_pico_dir[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char extra_codex_dir[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char extra_agents_dir[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    bool extra_has_hooks[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    bool extra_has_config[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    bool extra_has_pico[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    bool extra_has_codex[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    bool extra_has_agents[AI_MAX_EXTRA_WRITABLE_DIRS] = {false};
    for (size_t i = 0; i < extra_n; i++) {
        struct stat egst;
        char        egdir[PATH_MAX];
        char        egcommon[PATH_MAX];
        if (coding_resolve_git_dirs(
                extra_real[i], egdir, sizeof(egdir), egcommon, sizeof(egcommon))) {
            extra_has_hooks[i] =
                snprintf(extra_git_hooks[i], sizeof(extra_git_hooks[i]), "%s/hooks", egdir) <
                    (int)sizeof(extra_git_hooks[i]) &&
                stat(extra_git_hooks[i], &egst) == 0 && S_ISDIR(egst.st_mode);
            extra_has_config[i] =
                snprintf(extra_git_config[i], sizeof(extra_git_config[i]), "%s/config", egdir) <
                    (int)sizeof(extra_git_config[i]) &&
                stat(extra_git_config[i], &egst) == 0 && S_ISREG(egst.st_mode);
        }
        extra_has_pico[i] =
            snprintf(extra_pico_dir[i], sizeof(extra_pico_dir[i]), "%s/.pico-agent", extra_real[i]) <
                (int)sizeof(extra_pico_dir[i]) &&
            stat(extra_pico_dir[i], &egst) == 0 && S_ISDIR(egst.st_mode);
        extra_has_codex[i] =
            snprintf(extra_codex_dir[i], sizeof(extra_codex_dir[i]), "%s/.codex", extra_real[i]) <
                (int)sizeof(extra_codex_dir[i]) &&
            stat(extra_codex_dir[i], &egst) == 0 && S_ISDIR(egst.st_mode);
        extra_has_agents[i] =
            snprintf(extra_agents_dir[i], sizeof(extra_agents_dir[i]), "%s/.agents", extra_real[i]) <
                (int)sizeof(extra_agents_dir[i]) &&
            stat(extra_agents_dir[i], &egst) == 0 && S_ISDIR(egst.st_mode);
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
            set_err(err_buf,
                    err_cap,
                    "sandbox backend unavailable (PICO_AGENT_SANDBOX_STRICT=1 refuses unsandboxed execution)");
            return -1;
        }
    }

    pthread_mutex_lock(&s_bg_lock);
    int slot_idx = -1;
    for (int i = 0; i < BG_MAX_PROCS; i++) {
        if (s_slots[i].used && s_slots[i].running) {
            slot_drain_locked(&s_slots[i]);
            slot_reap_locked(&s_slots[i]);
        }
        if (!s_slots[i].used && slot_idx < 0) {
            slot_idx = i;
        }
    }
    if (slot_idx < 0) {
        /* Recycle an exited slot if all slots are occupied */
        for (int i = 0; i < BG_MAX_PROCS; i++) {
            if (!s_slots[i].running) {
                slot_free_locked(&s_slots[i]);
                slot_idx = i;
                break;
            }
        }
    }
    if (slot_idx < 0) {
        pthread_mutex_unlock(&s_bg_lock);
        set_err(err_buf, err_cap, "max background processes reached (8)");
        return -1;
    }

    int  in_pipe[2] = {-1, -1};
    int  out_pipe[2] = {-1, -1};
    int  pty_master = -1;
    int  pty_slave = -1;
    bool pty_ok = false;

    if (use_pty) {
        int m = posix_openpt(O_RDWR | O_NOCTTY);
        if (m >= 0) {
            char sname[128] = {0};
            if (grantpt(m) == 0 && unlockpt(m) == 0 &&
                ptsname_r(m, sname, sizeof(sname)) == 0) {
                int sl = open(sname, O_RDWR | O_NOCTTY);
                if (sl >= 0) {
                    int eff_cols = pty_cols;
                    int eff_rows = pty_rows;
                    if (eff_cols <= 0) eff_cols = 120;
                    if (eff_cols < 20) eff_cols = 20;
                    if (eff_cols > 500) eff_cols = 500;
                    if (eff_rows <= 0) eff_rows = 24;
                    if (eff_rows < 5) eff_rows = 5;
                    if (eff_rows > 200) eff_rows = 200;
                    struct winsize ws = {.ws_row = (unsigned short)eff_rows,
                                         .ws_col = (unsigned short)eff_cols};
                    (void)ioctl(sl, TIOCSWINSZ, &ws);
                    struct termios tio;
                    if (tcgetattr(sl, &tio) == 0) {
                        tio.c_lflag &= ~(tcflag_t)ECHO;
                        (void)tcsetattr(sl, TCSANOW, &tio);
                    }
                    pty_master = m;
                    pty_slave = sl;
                    pty_ok = true;
                } else {
                    close(m);
                }
            } else {
                close(m);
            }
        }
    }

    if (!pty_ok && (pipe(in_pipe) != 0 || pipe(out_pipe) != 0)) {
        if (in_pipe[0] >= 0) {
            close(in_pipe[0]);
            close(in_pipe[1]);
        }
        if (out_pipe[0] >= 0) {
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        pthread_mutex_unlock(&s_bg_lock);
        set_err(err_buf, err_cap, "failed to create pipes");
        return -1;
    }

    char* buf = (char*)calloc(BG_BUF_CAP, 1);
    if (!buf) {
        if (pty_ok) {
            close(pty_master);
            close(pty_slave);
        } else {
            close(in_pipe[0]);
            close(in_pipe[1]);
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        pthread_mutex_unlock(&s_bg_lock);
        set_err(err_buf, err_cap, "out of memory");
        return -1;
    }

    char** child_env = coding_shell_build_child_env(sandbox_mode);
    pid_t  pid = fork();
    if (pid < 0) {
        coding_shell_free_child_env(child_env);
        free(buf);
        if (pty_ok) {
            close(pty_master);
            close(pty_slave);
        } else {
            close(in_pipe[0]);
            close(in_pipe[1]);
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        pthread_mutex_unlock(&s_bg_lock);
        set_err(err_buf, err_cap, "fork failed");
        return -1;
    }

    if (pid == 0) {
        (void)setpgid(0, 0);
        if (pty_ok) {
            (void)setsid();
            if (!use_bwrap) {
                (void)ioctl(pty_slave, TIOCSCTTY, 0);
            }
            dup2(pty_slave, STDIN_FILENO);
            dup2(pty_slave, STDOUT_FILENO);
            dup2(pty_slave, STDERR_FILENO);
            if (pty_master > STDERR_FILENO) {
                close(pty_master);
            }
            if (pty_slave > STDERR_FILENO) {
                close(pty_slave);
            }
        } else {
            close(in_pipe[1]);
            close(out_pipe[0]);
            dup2(in_pipe[0], STDIN_FILENO);
            dup2(out_pipe[1], STDOUT_FILENO);
            dup2(out_pipe[1], STDERR_FILENO);
            close(in_pipe[0]);
            close(out_pipe[1]);
        }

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
                for (size_t i = 0; i < extra_n && idx + 3 < 150; i++) {
                    argv[idx++] = "--bind";
                    argv[idx++] = extra_real[i];
                    argv[idx++] = extra_real[i];
                }
                if (has_git_hooks && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_hooks_path;
                    argv[idx++] = git_hooks_path;
                }
                if (has_git_config && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_config_path;
                    argv[idx++] = git_config_path;
                }
                if (has_common_hooks && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_common_hooks;
                    argv[idx++] = git_common_hooks;
                }
                if (has_common_config && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = git_common_config;
                    argv[idx++] = git_common_config;
                }
                if (has_root_pico && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = root_pico_dir;
                    argv[idx++] = root_pico_dir;
                }
                if (has_root_codex && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = root_codex_dir;
                    argv[idx++] = root_codex_dir;
                }
                if (has_root_agents && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = root_agents_dir;
                    argv[idx++] = root_agents_dir;
                }
                for (size_t i = 0; i < extra_n && idx + 15 < 215; i++) {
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
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = root_real;
                    argv[idx++] = root_real;
                }
                for (size_t i = 0; i < extra_n && idx + 3 < 170; i++) {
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
                    root_real, extra_ptrs, extra_n, sandbox_mode, pty_ok, allow_network)) {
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

    (void)setpgid(pid, pid);
    coding_shell_free_child_env(child_env);
    if (pty_ok) {
        close(pty_slave);
        set_nb_cloexec(pty_master);
    } else {
        close(in_pipe[0]);
        close(out_pipe[1]);
        set_nb_cloexec(in_pipe[1]);
        set_nb_cloexec(out_pipe[0]);
    }

    bg_slot_t* s = &s_slots[slot_idx];
    memset(s, 0, sizeof(*s));
    s->used = true;
    s->running = true;
    s->is_pty = pty_ok;
    s->pid = pid;
    s->in_fd = pty_ok ? pty_master : in_pipe[1];
    s->out_fd = pty_ok ? pty_master : out_pipe[0];
    s->buf = buf;
    s->exit_code = -1;
    s->started_at = (int64_t)time(NULL);
    s_seq++;
    snprintf(s->proc_id, sizeof(s->proc_id), "bg_%u", s_seq);
    snprintf(s->command, sizeof(s->command), "%s", command);
    snprintf(s->cwd, sizeof(s->cwd), "%s", eff_cwd);

    if (out_proc_id && id_cap > 0) {
        snprintf(out_proc_id, id_cap, "%s", s->proc_id);
    }

    char proc_id_copy[32];
    snprintf(proc_id_copy, sizeof(proc_id_copy), "%s", s->proc_id);
    pthread_mutex_unlock(&s_bg_lock);

    if (wait_ms < 0) {
        wait_ms = 0;
    }
    if (wait_ms > BG_WAIT_MAX) {
        wait_ms = BG_WAIT_MAX;
    }
    return coding_bg_proc_poll(proc_id_copy,
                               NULL,
                               wait_ms,
                               out_initial_output,
                               out_running,
                               out_exit_code,
                               err_buf,
                               err_cap);
}

int
coding_bg_proc_start_ex(const char*        workspace_root,
                        const char* const* extra_dirs,
                        size_t             extra_cnt,
                        const char*        cwd,
                        const char*        command,
                        ai_sandbox_mode_t  sandbox_mode,
                        bool               allow_network,
                        bool               use_pty,
                        int                wait_ms,
                        char*              out_proc_id,
                        size_t             id_cap,
                        char**             out_initial_output,
                        bool*              out_running,
                        int*               out_exit_code,
                        char*              err_buf,
                        size_t             err_cap)
{
    return coding_bg_proc_start_pty(workspace_root,
                                    extra_dirs,
                                    extra_cnt,
                                    cwd,
                                    command,
                                    sandbox_mode,
                                    allow_network,
                                    use_pty,
                                    120,
                                    24,
                                    wait_ms,
                                    out_proc_id,
                                    id_cap,
                                    out_initial_output,
                                    out_running,
                                    out_exit_code,
                                    err_buf,
                                    err_cap);
}

int
coding_bg_proc_start(const char*        workspace_root,
                     const char* const* extra_dirs,
                     size_t             extra_cnt,
                     const char*        cwd,
                     const char*        command,
                     ai_sandbox_mode_t  sandbox_mode,
                     bool               allow_network,
                     int                wait_ms,
                     char*              out_proc_id,
                     size_t             id_cap,
                     char**             out_initial_output,
                     bool*              out_running,
                     int*               out_exit_code,
                     char*              err_buf,
                     size_t             err_cap)
{
    return coding_bg_proc_start_ex(workspace_root,
                                   extra_dirs,
                                   extra_cnt,
                                   cwd,
                                   command,
                                   sandbox_mode,
                                   allow_network,
                                   false,
                                   wait_ms,
                                   out_proc_id,
                                   id_cap,
                                   out_initial_output,
                                   out_running,
                                   out_exit_code,
                                   err_buf,
                                   err_cap);
}

int
coding_bg_proc_poll_cancel(const char*          proc_id,
                           const char*          stdin_data,
                           int                  wait_ms,
                           const volatile bool* cancel_token,
                           char**               out_chunk,
                           bool*                out_running,
                           int*                 out_exit_code,
                           char*                err_buf,
                           size_t               err_cap)
{
    if (out_chunk) {
        *out_chunk = NULL;
    }
    if (out_running) {
        *out_running = false;
    }
    if (out_exit_code) {
        *out_exit_code = -1;
    }
    if (wait_ms < 0) {
        wait_ms = BG_WAIT_DEFAULT;
    }
    if (wait_ms > BG_WAIT_MAX) {
        wait_ms = BG_WAIT_MAX;
    }

    pthread_mutex_lock(&s_bg_lock);
    bg_slot_t* s = find_slot_locked(proc_id);
    if (!s) {
        pthread_mutex_unlock(&s_bg_lock);
        set_err(err_buf, err_cap, "unknown proc_id");
        return -1;
    }

    if (stdin_data && stdin_data[0] && s->in_fd >= 0 && s->running) {
        size_t  len = strlen(stdin_data);
        size_t  off = 0;
        int64_t write_deadline = mono_ms() + 200;
        while (off < len) {
            ssize_t w = write(s->in_fd, stdin_data + off, len - off);
            if (w > 0) {
                off += (size_t)w;
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                int64_t rem = write_deadline - mono_ms();
                if (rem <= 0) {
                    break;
                }
                struct pollfd wpfd = {.fd = s->in_fd, .events = POLLOUT, .revents = 0};
                if (poll(&wpfd, 1, (int)rem) <= 0 ||
                    (wpfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                    break;
                }
            } else {
                break;
            }
        }
    }

    int64_t deadline = mono_ms() + (int64_t)wait_ms;
    for (;;) {
        if (cancel_token && *cancel_token) {
            break;
        }
        slot_drain_locked(s);
        slot_reap_locked(s);
        if (s->read_cursor < s->buf_len && wait_ms > 0) {
            /* Brief drain then return available output promptly */
            break;
        }
        if (!s->running && s->out_fd < 0) {
            break;
        }
        int64_t now = mono_ms();
        if (now >= deadline) {
            break;
        }
        int pfd_fd = s->out_fd;
        if (pfd_fd < 0) {
            pthread_mutex_unlock(&s_bg_lock);
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 25000000L};
            nanosleep(&ts, NULL);
            pthread_mutex_lock(&s_bg_lock);
            s = find_slot_locked(proc_id);
            if (!s) {
                pthread_mutex_unlock(&s_bg_lock);
                set_err(err_buf, err_cap, "process removed during poll");
                return -1;
            }
            continue;
        }
        int remain = (int)(deadline - now);
        if (remain > 25) {
            remain = 25;
        }
        pthread_mutex_unlock(&s_bg_lock);
        struct pollfd pfd = {.fd = pfd_fd, .events = POLLIN | POLLHUP, .revents = 0};
        (void)poll(&pfd, 1, remain);
        pthread_mutex_lock(&s_bg_lock);
        s = find_slot_locked(proc_id);
        if (!s) {
            pthread_mutex_unlock(&s_bg_lock);
            set_err(err_buf, err_cap, "process removed during poll");
            return -1;
        }
    }

    slot_drain_locked(s);
    slot_reap_locked(s);
    if (out_chunk) {
        *out_chunk = slot_consume_locked(s);
    }
    if (out_running) {
        *out_running = s->running;
    }
    if (out_exit_code) {
        *out_exit_code = s->exit_code;
    }
    pthread_mutex_unlock(&s_bg_lock);
    return 0;
}

int
coding_bg_proc_poll(const char* proc_id,
                    const char* stdin_data,
                    int         wait_ms,
                    char**      out_chunk,
                    bool*       out_running,
                    int*        out_exit_code,
                    char*       err_buf,
                    size_t      err_cap)
{
    return coding_bg_proc_poll_cancel(
        proc_id, stdin_data, wait_ms, NULL, out_chunk, out_running, out_exit_code, err_buf, err_cap);
}

int
coding_bg_proc_stop_signal(const char* proc_id,
                           int         sig,
                           int*        out_exit_code,
                           char*       err_buf,
                           size_t      err_cap)
{
    if (out_exit_code) {
        *out_exit_code = -1;
    }
    if (sig != SIGINT && sig != SIGTERM && sig != SIGKILL) {
        sig = SIGTERM;
    }
    pthread_mutex_lock(&s_bg_lock);
    bg_slot_t* s = find_slot_locked(proc_id);
    if (!s) {
        pthread_mutex_unlock(&s_bg_lock);
        set_err(err_buf, err_cap, "unknown proc_id");
        return -1;
    }
    pid_t pid = s->pid;
    bool  was_running = s->running;
    if (s->in_fd >= 0) {
        if (s->in_fd != s->out_fd) {
            close(s->in_fd);
        }
        s->in_fd = -1;
    }
    if (was_running && pid > 0) {
        (void)kill(-pid, sig);
    }
    pthread_mutex_unlock(&s_bg_lock);

    int exit_code = -1;
    if (was_running && pid > 0) {
        bool reaped = false;
        int  st = 0;
        for (int i = 0; i < 12; i++) {
            pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid) {
                reaped = true;
                break;
            }
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 25000000L};
            nanosleep(&ts, NULL);
        }
        if (!reaped) {
            (void)kill(-pid, SIGKILL);
            for (int i = 0; i < 20; i++) {
                pid_t w = waitpid(pid, &st, WNOHANG);
                if (w == pid || w < 0) {
                    reaped = (w == pid);
                    break;
                }
                struct timespec ts = {.tv_sec = 0, .tv_nsec = 20000000L};
                nanosleep(&ts, NULL);
            }
        }
        if (reaped) {
            if (WIFEXITED(st)) {
                exit_code = WEXITSTATUS(st);
            } else if (WIFSIGNALED(st)) {
                exit_code = 128 + WTERMSIG(st);
            }
        }
    }

    pthread_mutex_lock(&s_bg_lock);
    s = find_slot_locked(proc_id);
    if (s) {
        if (was_running) {
            s->running = false;
            s->exit_code = exit_code;
        } else {
            exit_code = s->exit_code;
        }
        slot_free_locked(s);
    }
    pthread_mutex_unlock(&s_bg_lock);

    if (out_exit_code) {
        *out_exit_code = exit_code;
    }
    return 0;
}

int
coding_bg_proc_stop(const char* proc_id, int* out_exit_code, char* err_buf, size_t err_cap)
{
    return coding_bg_proc_stop_signal(proc_id, SIGTERM, out_exit_code, err_buf, err_cap);
}

size_t
coding_bg_proc_list(coding_bg_proc_info_t* out, size_t max_items)
{
    if (!out || max_items == 0) {
        return 0;
    }
    pthread_mutex_lock(&s_bg_lock);
    size_t count = 0;
    for (int i = 0; i < BG_MAX_PROCS && count < max_items; i++) {
        if (!s_slots[i].used) {
            continue;
        }
        if (s_slots[i].running) {
            slot_drain_locked(&s_slots[i]);
            slot_reap_locked(&s_slots[i]);
        }
        memset(&out[count], 0, sizeof(out[count]));
        snprintf(out[count].proc_id, sizeof(out[count].proc_id), "%s", s_slots[i].proc_id);
        out[count].pid = s_slots[i].pid;
        snprintf(out[count].command, sizeof(out[count].command), "%s", s_slots[i].command);
        snprintf(out[count].cwd, sizeof(out[count].cwd), "%s", s_slots[i].cwd);
        out[count].running = s_slots[i].running;
        out[count].is_pty = s_slots[i].is_pty;
        out[count].exit_code = s_slots[i].exit_code;
        out[count].started_at = s_slots[i].started_at;
        out[count].total_output_bytes = s_slots[i].total_output_bytes;
        count++;
    }
    pthread_mutex_unlock(&s_bg_lock);
    return count;
}

void
coding_bg_proc_stop_all(void)
{
    char ids[BG_MAX_PROCS][32];
    size_t n = 0;
    pthread_mutex_lock(&s_bg_lock);
    for (int i = 0; i < BG_MAX_PROCS; i++) {
        if (s_slots[i].used) {
            snprintf(ids[n++], 32, "%s", s_slots[i].proc_id);
        }
    }
    pthread_mutex_unlock(&s_bg_lock);
    for (size_t i = 0; i < n; i++) {
        int ignored = 0;
        (void)coding_bg_proc_stop(ids[i], &ignored, NULL, 0);
    }
}

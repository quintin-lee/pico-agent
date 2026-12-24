#include "services/ai/coding/context/coding_bg_proc_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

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


int
coding_bg_proc_spawn_prepare(const char*             workspace_root,
                             const char* const*      extra_dirs,
                             size_t                  extra_cnt,
                             const char*             cwd,
                             ai_sandbox_mode_t       sandbox_mode,
                             bool                    allow_network,
                             bool                    use_pty,
                             int                     pty_cols,
                             int                     pty_rows,
                             coding_bg_spawn_plan_t* out_plan,
                             char*                   err_buf,
                             size_t                  err_cap)
{
    if (!out_plan) {
        coding_bg_proc_set_err(err_buf, err_cap, "invalid spawn plan");
        return -1;
    }
    memset(out_plan, 0, sizeof(*out_plan));
    out_plan->sandbox_mode = sandbox_mode;
    out_plan->allow_network = allow_network;
    out_plan->use_pty = use_pty;
    out_plan->pty_cols = pty_cols;
    out_plan->pty_rows = pty_rows;
    snprintf(out_plan->shell_path, sizeof(out_plan->shell_path), "/bin/sh");
    out_plan->login_shell = false;

    const char* raw_root = (workspace_root && workspace_root[0]) ? workspace_root : ".";
    if (!realpath(raw_root, out_plan->root_real)) {
        coding_bg_proc_set_err(err_buf, err_cap, "invalid workspace_root");
        return -1;
    }

    if (extra_dirs) {
        for (size_t i = 0; i < extra_cnt && out_plan->extra_n < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
            if (!extra_dirs[i] || !extra_dirs[i][0]) {
                continue;
            }
            char r[PATH_MAX];
            if (realpath(extra_dirs[i], r) != NULL) {
                snprintf(out_plan->extra_real[out_plan->extra_n++], PATH_MAX, "%s", r);
            }
        }
    }

    if (cwd && cwd[0]) {
        bool allow_out = (sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
        if (coding_resolve_path_ex(out_plan->root_real,
                                   extra_dirs,
                                   extra_cnt,
                                   cwd,
                                   false,
                                   allow_out,
                                   false,
                                   out_plan->eff_cwd,
                                   sizeof(out_plan->eff_cwd),
                                   err_buf,
                                   err_cap) != 0) {
            return -1;
        }
    } else {
        snprintf(out_plan->eff_cwd, sizeof(out_plan->eff_cwd), "%s", out_plan->root_real);
    }

    char        git_dir_root[PATH_MAX];
    char        git_common_root[PATH_MAX];
    struct stat gst;
    if (coding_resolve_git_dirs(
            out_plan->root_real, git_dir_root, sizeof(git_dir_root), git_common_root, sizeof(git_common_root))) {
        out_plan->has_git_hooks = snprintf(out_plan->git_hooks_path, sizeof(out_plan->git_hooks_path), "%s/hooks", git_dir_root) <
                            (int)sizeof(out_plan->git_hooks_path) &&
                        stat(out_plan->git_hooks_path, &gst) == 0 && S_ISDIR(gst.st_mode);
        out_plan->has_git_config = snprintf(out_plan->git_config_path, sizeof(out_plan->git_config_path), "%s/config", git_dir_root) <
                             (int)sizeof(out_plan->git_config_path) &&
                         stat(out_plan->git_config_path, &gst) == 0 && S_ISREG(gst.st_mode);
        if (git_common_root[0]) {
            out_plan->has_common_hooks =
                snprintf(out_plan->git_common_hooks, sizeof(out_plan->git_common_hooks), "%s/hooks", git_common_root) <
                    (int)sizeof(out_plan->git_common_hooks) &&
                stat(out_plan->git_common_hooks, &gst) == 0 && S_ISDIR(gst.st_mode);
            out_plan->has_common_config =
                snprintf(out_plan->git_common_config, sizeof(out_plan->git_common_config), "%s/config", git_common_root) <
                    (int)sizeof(out_plan->git_common_config) &&
                stat(out_plan->git_common_config, &gst) == 0 && S_ISREG(gst.st_mode);
        }
    }
    out_plan->has_root_pico =
        snprintf(out_plan->root_pico_dir, sizeof(out_plan->root_pico_dir), "%s/.pico-agent", out_plan->root_real) <
            (int)sizeof(out_plan->root_pico_dir) &&
        stat(out_plan->root_pico_dir, &gst) == 0 && S_ISDIR(gst.st_mode);
    out_plan->has_root_codex =
        snprintf(out_plan->root_codex_dir, sizeof(out_plan->root_codex_dir), "%s/.codex", out_plan->root_real) <
            (int)sizeof(out_plan->root_codex_dir) &&
        stat(out_plan->root_codex_dir, &gst) == 0 && S_ISDIR(gst.st_mode);
    out_plan->has_root_agents =
        snprintf(out_plan->root_agents_dir, sizeof(out_plan->root_agents_dir), "%s/.agents", out_plan->root_real) <
            (int)sizeof(out_plan->root_agents_dir) &&
        stat(out_plan->root_agents_dir, &gst) == 0 && S_ISDIR(gst.st_mode);

    for (size_t i = 0; i < out_plan->extra_n; i++) {
        struct stat egst;
        char        egdir[PATH_MAX];
        char        egcommon[PATH_MAX];
        if (coding_resolve_git_dirs(
                out_plan->extra_real[i], egdir, sizeof(egdir), egcommon, sizeof(egcommon))) {
            out_plan->extra_has_hooks[i] =
                snprintf(out_plan->extra_git_hooks[i], sizeof(out_plan->extra_git_hooks[i]), "%s/hooks", egdir) <
                    (int)sizeof(out_plan->extra_git_hooks[i]) &&
                stat(out_plan->extra_git_hooks[i], &egst) == 0 && S_ISDIR(egst.st_mode);
            out_plan->extra_has_config[i] =
                snprintf(out_plan->extra_git_config[i], sizeof(out_plan->extra_git_config[i]), "%s/config", egdir) <
                    (int)sizeof(out_plan->extra_git_config[i]) &&
                stat(out_plan->extra_git_config[i], &egst) == 0 && S_ISREG(egst.st_mode);
        }
        out_plan->extra_has_pico[i] =
            snprintf(out_plan->extra_pico_dir[i], sizeof(out_plan->extra_pico_dir[i]), "%s/.pico-agent", out_plan->extra_real[i]) <
                (int)sizeof(out_plan->extra_pico_dir[i]) &&
            stat(out_plan->extra_pico_dir[i], &egst) == 0 && S_ISDIR(egst.st_mode);
        out_plan->extra_has_codex[i] =
            snprintf(out_plan->extra_codex_dir[i], sizeof(out_plan->extra_codex_dir[i]), "%s/.codex", out_plan->extra_real[i]) <
                (int)sizeof(out_plan->extra_codex_dir[i]) &&
            stat(out_plan->extra_codex_dir[i], &egst) == 0 && S_ISDIR(egst.st_mode);
        out_plan->extra_has_agents[i] =
            snprintf(out_plan->extra_agents_dir[i], sizeof(out_plan->extra_agents_dir[i]), "%s/.agents", out_plan->extra_real[i]) <
                (int)sizeof(out_plan->extra_agents_dir[i]) &&
            stat(out_plan->extra_agents_dir[i], &egst) == 0 && S_ISDIR(egst.st_mode);
    }

    const char* forced_backend = getenv("PICO_AGENT_SANDBOX_BACKEND");
    if (sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
        if (forced_backend && strcasecmp(forced_backend, "landlock") == 0) {
            out_plan->use_landlock = coding_landlock_available();
        } else if (forced_backend && strcasecmp(forced_backend, "direct") == 0) {
            out_plan->use_bwrap = false;
            out_plan->use_landlock = false;
        } else {
            out_plan->use_bwrap = coding_bwrap_available();
            out_plan->use_landlock = !out_plan->use_bwrap && coding_landlock_available();
        }
    }
    out_plan->use_unshare_pid = out_plan->use_bwrap && coding_bwrap_unshare_pid_available();
    out_plan->use_cap_drop = out_plan->use_bwrap && coding_bwrap_cap_drop_available();
    if (sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS && !out_plan->use_bwrap && !out_plan->use_landlock) {
        const char* strict_sb = getenv("PICO_AGENT_SANDBOX_STRICT");
        if (strict_sb && strcmp(strict_sb, "1") == 0) {
            coding_bg_proc_set_err(err_buf,
                    err_cap,
                    "sandbox backend unavailable (PICO_AGENT_SANDBOX_STRICT=1 refuses unsandboxed execution)");
            return -1;
        }
    }

    return 0;
}

int
coding_bg_proc_spawn_launch(const coding_bg_spawn_plan_t* plan,
                            const char*                   command,
                            coding_bg_spawn_result_t*     out_res,
                            char*                         err_buf,
                            size_t                        err_cap)
{
    if (!plan || !command || !command[0] || !out_res) {
        coding_bg_proc_set_err(err_buf, err_cap, "invalid spawn launch arguments");
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    out_res->pid = -1;
    out_res->in_fd = -1;
    out_res->out_fd = -1;

    int  in_pipe[2] = {-1, -1};
    int  out_pipe[2] = {-1, -1};
    int  pty_master = -1;
    int  pty_slave = -1;
    bool pty_ok = false;

    if (plan->use_pty) {
        int m = posix_openpt(O_RDWR | O_NOCTTY);
        if (m >= 0) {
            char sname[128] = {0};
            if (grantpt(m) == 0 && unlockpt(m) == 0 &&
                ptsname_r(m, sname, sizeof(sname)) == 0) {
                int sl = open(sname, O_RDWR | O_NOCTTY);
                if (sl >= 0) {
                    int eff_cols = plan->pty_cols;
                    int eff_rows = plan->pty_rows;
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
        coding_bg_proc_set_err(err_buf, err_cap, "failed to create pipes");
        return -1;
    }

    char** child_env = coding_shell_build_child_env(plan->sandbox_mode);
    pid_t  pid = fork();
    if (pid < 0) {
        coding_shell_free_child_env(child_env);
        if (pty_ok) {
            close(pty_master);
            close(pty_slave);
        } else {
            close(in_pipe[0]);
            close(in_pipe[1]);
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        coding_bg_proc_set_err(err_buf, err_cap, "fork failed");
        return -1;
    }

    if (pid == 0) {
        (void)setpgid(0, 0);
        if (pty_ok) {
            (void)setsid();
            if (!plan->use_bwrap) {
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
        if (plan->sandbox_mode != AI_SANDBOX_DANGER_FULL_ACCESS) {
            struct rlimit rl = {0, 0};
            (void)setrlimit(RLIMIT_CORE, &rl);
        }
#endif
        if (plan->use_bwrap) {
            const char* argv[224];
            int         idx = 0;
            argv[idx++] = "bwrap";
            /* Do NOT pass --die-with-parent for persistent background/PTY processes:
             * Linux PR_SET_PDEATHSIG fires when the spawning *thread* (e.g. an RPC
             * or turn worker thread) exits, sending SIGKILL (137) to the child.
             * pico-agent cleans up all background processes via coding_bg_proc_stop_all(). */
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
            if (plan->use_unshare_pid) {
                argv[idx++] = "--unshare-pid";
            }
            if (plan->use_cap_drop) {
                argv[idx++] = "--cap-drop";
                argv[idx++] = "ALL";
            }
            if (!plan->allow_network) {
                argv[idx++] = "--unshare-net";
            }
            if (plan->sandbox_mode == AI_SANDBOX_WORKSPACE_WRITE) {
                argv[idx++] = "--bind";
                argv[idx++] = plan->root_real;
                argv[idx++] = plan->root_real;
                for (size_t i = 0; i < plan->extra_n && idx + 3 < 150; i++) {
                    argv[idx++] = "--bind";
                    argv[idx++] = plan->extra_real[i];
                    argv[idx++] = plan->extra_real[i];
                }
                if (plan->has_git_hooks && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = plan->git_hooks_path;
                    argv[idx++] = plan->git_hooks_path;
                }
                if (plan->has_git_config && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = plan->git_config_path;
                    argv[idx++] = plan->git_config_path;
                }
                if (plan->has_common_hooks && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = plan->git_common_hooks;
                    argv[idx++] = plan->git_common_hooks;
                }
                if (plan->has_common_config && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = plan->git_common_config;
                    argv[idx++] = plan->git_common_config;
                }
                if (plan->has_root_pico && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = plan->root_pico_dir;
                    argv[idx++] = plan->root_pico_dir;
                }
                if (plan->has_root_codex && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = plan->root_codex_dir;
                    argv[idx++] = plan->root_codex_dir;
                }
                if (plan->has_root_agents && idx + 3 < 170) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = plan->root_agents_dir;
                    argv[idx++] = plan->root_agents_dir;
                }
                for (size_t i = 0; i < plan->extra_n && idx + 15 < 215; i++) {
                    if (plan->extra_has_hooks[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = plan->extra_git_hooks[i];
                        argv[idx++] = plan->extra_git_hooks[i];
                    }
                    if (plan->extra_has_config[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = plan->extra_git_config[i];
                        argv[idx++] = plan->extra_git_config[i];
                    }
                    if (plan->extra_has_pico[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = plan->extra_pico_dir[i];
                        argv[idx++] = plan->extra_pico_dir[i];
                    }
                    if (plan->extra_has_codex[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = plan->extra_codex_dir[i];
                        argv[idx++] = plan->extra_codex_dir[i];
                    }
                    if (plan->extra_has_agents[i]) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = plan->extra_agents_dir[i];
                        argv[idx++] = plan->extra_agents_dir[i];
                    }
                }
            } else {
                if (strncmp(plan->root_real, "/tmp/", 5) == 0 || strcmp(plan->root_real, "/tmp") == 0) {
                    argv[idx++] = "--ro-bind";
                    argv[idx++] = plan->root_real;
                    argv[idx++] = plan->root_real;
                }
                for (size_t i = 0; i < plan->extra_n && idx + 3 < 170; i++) {
                    if (strncmp(plan->extra_real[i], "/tmp/", 5) == 0 ||
                        strcmp(plan->extra_real[i], "/tmp") == 0) {
                        argv[idx++] = "--ro-bind";
                        argv[idx++] = plan->extra_real[i];
                        argv[idx++] = plan->extra_real[i];
                    }
                }
            }
            argv[idx++] = "--chdir";
            argv[idx++] = plan->eff_cwd;
            argv[idx++] = "--";
            argv[idx++] = plan->shell_path[0] ? plan->shell_path : "/bin/sh";
            argv[idx++] = plan->login_shell ? "-lc" : "-c";
            argv[idx++] = command;
            argv[idx] = NULL;
            execvpe("bwrap", (char* const*)argv, child_env);
            _exit(127);
        }

        if (plan->use_landlock) {
            const char* extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
            for (size_t i = 0; i < plan->extra_n; i++) {
                extra_ptrs[i] = plan->extra_real[i];
            }
            if (!coding_landlock_apply_ex(
                    plan->root_real, extra_ptrs, plan->extra_n, plan->sandbox_mode, pty_ok, plan->allow_network)) {
                _exit(125);
            }
        }
        if (chdir(plan->eff_cwd) != 0) {
            _exit(126);
        }
        {
            const char* sh_bin = plan->shell_path[0] ? plan->shell_path : "/bin/sh";
            const char* sh_flag = plan->login_shell ? "-lc" : "-c";
            char* const sh_argv[] = {(char*)sh_bin, (char*)sh_flag, (char*)command, NULL};
            execve(sh_bin, sh_argv, child_env);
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


    out_res->pid = pid;
    out_res->is_pty = pty_ok;
    out_res->in_fd = pty_ok ? pty_master : in_pipe[1];
    out_res->out_fd = pty_ok ? pty_master : out_pipe[0];
    return 0;
}

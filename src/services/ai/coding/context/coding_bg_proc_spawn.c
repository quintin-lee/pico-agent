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
    out_plan->use_pty = use_pty;
    out_plan->pty_cols = pty_cols;
    out_plan->pty_rows = pty_rows;
    snprintf(out_plan->shell_path, sizeof(out_plan->shell_path), "/bin/sh");
    out_plan->login_shell = false;

    return coding_sandbox_plan_prepare(workspace_root,
                                       extra_dirs,
                                       extra_cnt,
                                       cwd,
                                       sandbox_mode,
                                       allow_network,
                                       &out_plan->sb,
                                       err_buf,
                                       err_cap);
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
        int m = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (m >= 0) {
            char sname[128] = {0};
            if (grantpt(m) == 0 && unlockpt(m) == 0 &&
                ptsname_r(m, sname, sizeof(sname)) == 0) {
                int sl = open(sname, O_RDWR | O_NOCTTY | O_CLOEXEC);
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

    if (!pty_ok && (pipe2(in_pipe, O_CLOEXEC) != 0 || pipe2(out_pipe, O_CLOEXEC) != 0)) {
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

    char** child_env = coding_shell_build_child_env(plan->sb.sandbox_mode);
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
            if (!plan->sb.use_bwrap) {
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

        coding_sandbox_apply_child_hardening(plan->sb.sandbox_mode);
        const char* sh_bin = plan->shell_path[0] ? plan->shell_path : "/bin/sh";
        const char* sh_flag = plan->login_shell ? "-lc" : "-c";
        if (plan->sb.use_bwrap) {
            const char* argv[CODING_SANDBOX_BWRAP_ARGV_CAP];
            /* Do NOT pass --die-with-parent for persistent background/PTY processes:
             * Linux PR_SET_PDEATHSIG fires when the spawning *thread* exits.
             * pico-agent cleans up all background processes via coding_bg_proc_stop_all(). */
            size_t bargc = coding_sandbox_build_bwrap_argv(
                &plan->sb, false, sh_bin, sh_flag, command, argv, sizeof(argv) / sizeof(argv[0]));
            if (bargc == 0) {
                _exit(128); /* fail-closed: never exec a weakened sandbox */
            }
            execvpe("bwrap", (char* const*)argv, child_env);
            _exit(127);
        }

        if (plan->sb.use_landlock) {
            const char* extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
            for (size_t i = 0; i < plan->sb.extra_n; i++) {
                extra_ptrs[i] = plan->sb.extra_real[i];
            }
            if (!coding_landlock_apply_ex(plan->sb.root_real,
                                          extra_ptrs,
                                          plan->sb.extra_n,
                                          plan->sb.sandbox_mode,
                                          pty_ok,
                                          plan->sb.allow_network)) {
                _exit(125);
            }
        }
        if (chdir(plan->sb.eff_cwd) != 0) {
            _exit(126);
        }
        {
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

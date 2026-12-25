#include "services/ai/coding/context/coding_bg_proc_slots_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static bool
is_allowed_shell_path(const char* shell)
{
    if (!shell || !shell[0]) {
        return false;
    }
    if (strcmp(shell, "/bin/sh") == 0 || strcmp(shell, "/bin/bash") == 0 ||
        strcmp(shell, "/usr/bin/bash") == 0 || strcmp(shell, "/bin/zsh") == 0 ||
        strcmp(shell, "/usr/bin/zsh") == 0 || strcmp(shell, "/bin/dash") == 0 ||
        strcmp(shell, "/usr/bin/sh") == 0) {
        return access(shell, X_OK) == 0;
    }
    return false;
}

int
coding_bg_proc_start_unified(const char*                   workspace_root,
                             const char* const*            extra_dirs,
                             size_t                        extra_cnt,
                             const char*                   cwd,
                             const char*                   command,
                             ai_sandbox_mode_t             sandbox_mode,
                             bool                          allow_network,
                             const coding_bg_start_opts_t* opts,
                             char*                         out_proc_id,
                             size_t                        id_cap,
                             int*                          out_session_id,
                             char**                        out_initial_output,
                             bool*                         out_running,
                             int*                          out_exit_code,
                             bool*                         out_truncated,
                             char*                         err_buf,
                             size_t                        err_cap)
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
    if (out_session_id) {
        *out_session_id = -1;
    }
    if (out_truncated) {
        *out_truncated = false;
    }
    if (!command || !command[0]) {
        coding_bg_proc_set_err(err_buf, err_cap, "command is required");
        return -1;
    }

    bool   use_pty = opts ? opts->use_pty : false;
    int    pty_cols = (opts && opts->pty_cols > 0) ? opts->pty_cols : 120;
    int    pty_rows = (opts && opts->pty_rows > 0) ? opts->pty_rows : 24;
    int    wait_ms = opts ? opts->wait_ms : CODING_BG_WAIT_DEFAULT;
    bool   auto_reap = opts ? opts->auto_reap_on_exit : false;
    bool   yield_idle = opts ? opts->yield_until_idle : false;
    size_t max_out = opts ? opts->max_output_bytes : 0;

    coding_bg_spawn_plan_t* plan = (coding_bg_spawn_plan_t*)calloc(1, sizeof(*plan));
    if (!plan) {
        coding_bg_proc_set_err(err_buf, err_cap, "out of memory");
        return -1;
    }
    if (coding_bg_proc_spawn_prepare(workspace_root,
                                     extra_dirs,
                                     extra_cnt,
                                     cwd,
                                     sandbox_mode,
                                     allow_network,
                                     use_pty,
                                     pty_cols,
                                     pty_rows,
                                     plan,
                                     err_buf,
                                     err_cap) != 0) {
        free(plan);
        return -1;
    }
    if (opts && opts->shell && opts->shell[0] && is_allowed_shell_path(opts->shell)) {
        snprintf(plan->shell_path, sizeof(plan->shell_path), "%s", opts->shell);
    }
    plan->login_shell = opts ? opts->login : false;

    coding_bg_proc_priv_lock();
    coding_bg_slot_t* slots = coding_bg_proc_priv_slots();
    int               slot_idx = -1;
    for (int i = 0; i < CODING_BG_MAX_PROCS; i++) {
        if (slots[i].used && slots[i].running) {
            coding_bg_proc_priv_slot_drain_locked(&slots[i]);
            coding_bg_proc_priv_slot_reap_locked(&slots[i]);
        }
        if (!slots[i].used && slot_idx < 0) {
            slot_idx = i;
        }
    }
    if (slot_idx < 0) {
        /* Recycle an exited slot if all slots are occupied */
        for (int i = 0; i < CODING_BG_MAX_PROCS; i++) {
            if (!slots[i].running) {
                coding_bg_proc_priv_slot_free_locked(&slots[i]);
                slot_idx = i;
                break;
            }
        }
    }
    if (slot_idx < 0) {
        coding_bg_proc_priv_unlock();
        free(plan);
        coding_bg_proc_set_err(err_buf, err_cap, "max background processes reached (32)");
        return -1;
    }

    char* buf = (char*)calloc(CODING_BG_BUF_CAP, 1);
    if (!buf) {
        coding_bg_proc_priv_unlock();
        free(plan);
        coding_bg_proc_set_err(err_buf, err_cap, "out of memory");
        return -1;
    }

    coding_bg_spawn_result_t spawned;
    if (coding_bg_proc_spawn_launch(plan, command, &spawned, err_buf, err_cap) != 0) {
        free(buf);
        coding_bg_proc_priv_unlock();
        free(plan);
        return -1;
    }

    coding_bg_slot_t* s = &slots[slot_idx];
    memset(s, 0, sizeof(*s));
    s->used = true;
    s->running = true;
    s->is_pty = spawned.is_pty;
    s->pid = spawned.pid;
    s->in_fd = spawned.in_fd;
    s->out_fd = spawned.out_fd;
    s->buf = buf;
    s->exit_code = -1;
    s->started_at = (int64_t)time(NULL);
    unsigned seq = coding_bg_proc_priv_next_seq();
    s->session_id = (int)seq;
    snprintf(s->proc_id, sizeof(s->proc_id), "bg_%u", seq);
    snprintf(s->command, sizeof(s->command), "%s", command);
    snprintf(s->cwd, sizeof(s->cwd), "%s", plan->sb.eff_cwd);
    free(plan);

    if (out_proc_id && id_cap > 0) {
        snprintf(out_proc_id, id_cap, "%s", s->proc_id);
    }
    if (out_session_id) {
        *out_session_id = s->session_id;
    }

    char proc_id_copy[32];
    snprintf(proc_id_copy, sizeof(proc_id_copy), "%s", s->proc_id);
    coding_bg_proc_priv_unlock();

    if (wait_ms < 0) {
        wait_ms = 0;
    }
    if (wait_ms > CODING_BG_WAIT_MAX) {
        wait_ms = CODING_BG_WAIT_MAX;
    }
    const volatile bool* cancel_tok = opts ? opts->cancel_token : NULL;
    return coding_bg_proc_poll_unified(proc_id_copy,
                                       NULL,
                                       wait_ms,
                                       yield_idle,
                                       auto_reap,
                                       max_out,
                                       cancel_tok,
                                       out_session_id,
                                       out_proc_id,
                                       id_cap,
                                       out_initial_output,
                                       out_running,
                                       out_exit_code,
                                       out_truncated,
                                       err_buf,
                                       err_cap);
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
    coding_bg_start_opts_t opts = {
        .shell = NULL,
        .login = false,
        .use_pty = use_pty,
        .pty_cols = pty_cols,
        .pty_rows = pty_rows,
        .wait_ms = wait_ms,
        .auto_reap_on_exit = false,
        .yield_until_idle = false,
        .max_output_bytes = 0,
    };
    return coding_bg_proc_start_unified(workspace_root,
                                        extra_dirs,
                                        extra_cnt,
                                        cwd,
                                        command,
                                        sandbox_mode,
                                        allow_network,
                                        &opts,
                                        out_proc_id,
                                        id_cap,
                                        NULL,
                                        out_initial_output,
                                        out_running,
                                        out_exit_code,
                                        NULL,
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

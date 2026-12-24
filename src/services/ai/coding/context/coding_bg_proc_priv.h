#ifndef PICO_AGENT_CODING_BG_PROC_PRIV_H
#define PICO_AGENT_CODING_BG_PROC_PRIV_H

#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>

typedef struct {
    coding_sandbox_launch_plan_t sb;
    bool                         use_pty;
    int                          pty_cols;
    int                          pty_rows;
    char                         shell_path[PATH_MAX];
    bool                         login_shell;
} coding_bg_spawn_plan_t;

typedef struct {
    pid_t pid;
    int   in_fd;
    int   out_fd;
    bool  is_pty;
} coding_bg_spawn_result_t;

static inline void
coding_bg_proc_set_err(char* buf, size_t cap, const char* msg)
{
    if (buf && cap > 0) {
        snprintf(buf, cap, "%s", msg ? msg : "error");
    }
}

/* Exported by coding_bg_proc_spawn.c */
int coding_bg_proc_spawn_prepare(const char*             workspace_root,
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
                                 size_t                  err_cap);

int coding_bg_proc_spawn_launch(const coding_bg_spawn_plan_t* plan,
                                const char*                   command,
                                coding_bg_spawn_result_t*     out_res,
                                char*                         err_buf,
                                size_t                        err_cap);

#endif /* PICO_AGENT_CODING_BG_PROC_PRIV_H */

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
    char              root_real[PATH_MAX];
    char              extra_real[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t            extra_n;
    char              eff_cwd[PATH_MAX];
    char              git_hooks_path[PATH_MAX + 32];
    char              git_config_path[PATH_MAX + 32];
    char              git_common_hooks[PATH_MAX + 32];
    char              git_common_config[PATH_MAX + 32];
    char              root_pico_dir[PATH_MAX + 32];
    char              root_codex_dir[PATH_MAX + 32];
    char              root_agents_dir[PATH_MAX + 32];
    bool              has_git_hooks;
    bool              has_git_config;
    bool              has_common_hooks;
    bool              has_common_config;
    bool              has_root_pico;
    bool              has_root_codex;
    bool              has_root_agents;
    char              extra_git_hooks[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char              extra_git_config[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char              extra_pico_dir[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char              extra_codex_dir[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    char              extra_agents_dir[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX + 32];
    bool              extra_has_hooks[AI_MAX_EXTRA_WRITABLE_DIRS];
    bool              extra_has_config[AI_MAX_EXTRA_WRITABLE_DIRS];
    bool              extra_has_pico[AI_MAX_EXTRA_WRITABLE_DIRS];
    bool              extra_has_codex[AI_MAX_EXTRA_WRITABLE_DIRS];
    bool              extra_has_agents[AI_MAX_EXTRA_WRITABLE_DIRS];
    ai_sandbox_mode_t sandbox_mode;
    bool              allow_network;
    bool              use_pty;
    int               pty_cols;
    int               pty_rows;
    char              shell_path[PATH_MAX];
    bool              login_shell;
    bool              use_bwrap;
    bool              use_landlock;
    bool              use_unshare_pid;
    bool              use_cap_drop;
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

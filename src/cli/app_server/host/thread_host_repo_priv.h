#pragma once

#include "cli/app_server/host/thread_host_priv.h"
#include "services/ai/coding/worktree/coding_worktree.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TH_DIFF_MAX_BYTES 262144
#define TH_CMD_MAX_BYTES  524288
#define TH_EXEC_TIMEOUT_MS 15000
#define TH_MAX_TERMINALS  16

typedef struct {
    char                 proj_id[64];
    char                 proj_path[PATH_MAX];
    char                 cwd[PATH_MAX];
    char                 thread_id[64];
    bool                 is_worktree;
    ai_sandbox_mode_t    sandbox;
    ai_approval_policy_t approval;
} th_repo_target_t;

typedef struct {
    bool    used;
    bool    running;
    bool    exit_emitted;
    char    terminal_id[32];
    char    project_id[64];
    char    cwd[PATH_MAX];
    char    title[128];
    int     exit_code;
    int64_t created_at;
} th_terminal_t;

/* thread_host_repo.c */
bool th_resolve_repo_target(thread_host_t*      h,
                            const csilk_json_t* params,
                            th_repo_target_t*   out,
                            char*               err_buf,
                            size_t              err_cap);
bool th_is_safe_rel_repo_path(const char* rel);
int  th_exec_argv(const char* cwd,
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
                  size_t      err_cap);
void th_sanitize_utf8_cap(char** buf, size_t max_bytes, bool* out_truncated);

/* thread_host_worktree.c */
csilk_json_t* th_worktree_to_json(const coding_worktree_info_t* w);
void th_handle_wt_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_wt_create(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_wt_diff(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_wt_apply(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_wt_merge(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_wt_remove(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_wt_clean(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_thread_handoff(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);

/* thread_host_terminal.c */
void th_handle_term_start(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_term_write(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_term_poll(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_term_resize(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_term_terminate(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_term_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);

/* thread_host_github.c */
void th_handle_pr_status(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_pr_view(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_pr_comment(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_pr_review(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_pr_checkout(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);

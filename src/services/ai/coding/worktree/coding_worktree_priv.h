#pragma once

#include "services/ai/coding/worktree/coding_worktree.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>

/* coding_worktree.c */
extern void    wt_set_err(char* err_buf, size_t err_cap, const char* msg);
extern bool    wt_trim_newline(char* s);
extern uint64_t wt_fnv1a64(const char* s);
extern bool    wt_mkdir_p(const char* path, mode_t mode);
extern bool    wt_get_pico_home(char* out, size_t cap);
extern int     wt_git_exec_dyn(const char*  cwd,
                               char* const  argv[],
                               const char*  stdin_data,
                               size_t       stdin_len,
                               char**       out_stdout,
                               size_t*      out_stdout_len,
                               char*        err_buf,
                               size_t       err_cap,
                               size_t       max_out);
extern int     wt_git_exec_buf(const char* cwd, char* const argv[],
                                char* out_buf, size_t out_cap,
                                char* err_buf, size_t err_cap);
extern bool    wt_read_first_line(const char* path, char* out, size_t cap);
extern bool    wt_build_managed_dir(const char* main_repo, const char* name, char* out_dir, size_t cap);
extern void    wt_inspect_status(const char* main_repo, coding_worktree_info_t* info);
extern int     wt_compute_base_commit(const coding_worktree_info_t* info, char* out_base, size_t cap);

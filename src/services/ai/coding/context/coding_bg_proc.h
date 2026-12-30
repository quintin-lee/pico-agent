#pragma once

#include "services/ai/coding/context/coding_types.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char    proc_id[32];
    int     session_id;
    pid_t   pid;
    char    command[256];
    char    cwd[PATH_MAX];
    bool    running;
    bool    is_pty;
    int     exit_code;
    int64_t started_at;
    size_t  total_output_bytes;
} coding_bg_proc_info_t;

typedef struct {
    const char* shell;
    bool        login;
    bool        use_pty;
    int         pty_cols;
    int         pty_rows;
    int         wait_ms;
    bool        auto_reap_on_exit;
    bool                 yield_until_idle;
    size_t               max_output_bytes;
    const volatile bool* cancel_token;
} coding_bg_start_opts_t;

int coding_bg_proc_start_unified(const char*                   workspace_root,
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
                                 size_t                        err_cap);

int coding_bg_proc_poll_unified(const char*          proc_id,
                                const char*          stdin_data,
                                int                  wait_ms,
                                bool                 yield_until_idle,
                                bool                 auto_reap_on_exit,
                                size_t               max_output_bytes,
                                const volatile bool* cancel_token,
                                int*                 out_session_id,
                                char*                out_proc_id,
                                size_t               id_cap,
                                char**               out_chunk,
                                bool*                out_running,
                                int*                 out_exit_code,
                                bool*                out_truncated,
                                char*                err_buf,
                                size_t               err_cap);

int coding_bg_proc_get_session_id(const char* proc_id);

/** Copy current metadata for a background process slot. Returns 0 on success,
 *  -1 when the slot does not exist. */
int coding_bg_proc_get_info(const char* proc_id, coding_bg_proc_info_t* out);

int coding_bg_proc_start_pty(const char*        workspace_root,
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
                             size_t             err_cap);

int coding_bg_proc_start_ex(const char*        workspace_root,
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
                            size_t             err_cap);

int coding_bg_proc_start(const char*        workspace_root,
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
                         size_t             err_cap);

int coding_bg_proc_poll_cancel(const char*          proc_id,
                               const char*          stdin_data,
                               int                  wait_ms,
                               const volatile bool* cancel_token,
                               char**               out_chunk,
                               bool*                out_running,
                               int*                 out_exit_code,
                               char*                err_buf,
                               size_t               err_cap);

int coding_bg_proc_poll(const char* proc_id,
                        const char* stdin_data,
                        int         wait_ms,
                        char**      out_chunk,
                        bool*       out_running,
                        int*        out_exit_code,
                        char*       err_buf,
                        size_t      err_cap);

int coding_bg_proc_stop_signal(const char* proc_id,
                               int         sig,
                               int*        out_exit_code,
                               char*       err_buf,
                               size_t      err_cap);

int coding_bg_proc_stop(const char* proc_id,
                        int*        out_exit_code,
                        char*       err_buf,
                        size_t      err_cap);

int coding_bg_proc_resize(const char* proc_id,
                          int         cols,
                          int         rows,
                          char*       err_buf,
                          size_t      err_cap);

size_t coding_bg_proc_list(coding_bg_proc_info_t* out, size_t max_items);

void coding_bg_proc_stop_all(void);

#ifdef __cplusplus
}
#endif

#pragma once

#include "services/ai/coding/lsp/coding_lsp.h"

#include <pthread.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#define CODING_LSP_POOL_CAP       8
#define CODING_LSP_BACKOFF_CAP    16
#define CODING_LSP_BACKOFF_MS     30000
#define CODING_LSP_MAX_FRAME_SIZE (4 * 1024 * 1024)
#define CODING_LSP_MAX_DOC_BYTES  (2 * 1024 * 1024)
#define CODING_LSP_PENDING_CAP    32

typedef struct {
    char   uri[PATH_MAX + 32];
    char   path[PATH_MAX];
    int    version;
    time_t mtime_sec;
    long   mtime_nsec;
    off_t  size;
} coding_lsp_doc_state_t;

typedef struct {
    char     uri[PATH_MAX + 32];
    char*    diagnostics_json;
    int64_t  updated_ms;
    uint64_t seq;
} coding_lsp_diag_entry_t;

typedef struct {
    char   language_id[32];
    char   server_key[32];
    char   command[PATH_MAX];
    char   args[16][PATH_MAX];
    size_t arg_count;
    bool   is_builtin;
    bool   found;
    bool   disabled;
} coding_lsp_resolved_server_t;

typedef struct {
    int64_t         id;
    bool            in_use;
    bool            done;
    bool            cancelled;
    csilk_json_t*   response;
    pthread_cond_t  cv;
} coding_lsp_pending_t;

typedef struct {
    pid_t                    child_pid;
    int                      read_fd;
    int                      write_fd;
    int                      err_fd;
    pthread_mutex_t          mu;
    pthread_mutex_t          write_mu;
    pthread_mutex_t          state_mu;
    pthread_cond_t           diag_cv;
    pthread_t                reader_thread;
    bool                     reader_running;
    bool                     stop_reader;
    coding_lsp_pending_t     pending[CODING_LSP_PENDING_CAP];
    int64_t                  next_id;
    int64_t                  last_used_ms;
    char                     workspace_root[PATH_MAX];
    char                     server_key[32];
    char                     server_name[64];
    bool                     initialized;
    bool                     dead;
    bool                     indexing;
    int                      active_progress;
    bool                     cap_definition;
    bool                     cap_declaration;
    bool                     cap_implementation;
    bool                     cap_references;
    bool                     cap_hover;
    bool                     cap_doc_symbol;
    bool                     cap_ws_symbol;
    bool                     cap_call_hierarchy;
    bool                     cap_pull_diagnostics;
    char*                    rbuf;
    size_t                   rhead;
    size_t                   rtail;
    size_t                   rcap;
    char                     stderr_tail[512];
    coding_lsp_doc_state_t*  docs;
    size_t                   doc_count;
    size_t                   doc_cap;
    coding_lsp_diag_entry_t* diags;
    size_t                   diag_count;
    size_t                   diag_cap;
    uint64_t                 diag_seq;
} coding_lsp_client_t;

/* coding_lsp_transport.c */
int64_t coding_lsp_now_ms(void);
void    coding_lsp_drain_stderr(coding_lsp_client_t* c);
int     coding_lsp_write_json(coding_lsp_client_t* c,
                              const csilk_json_t*  msg,
                              int64_t              deadline_ms,
                              const volatile bool* cancel,
                              char*                err,
                              size_t               err_cap);
csilk_json_t* coding_lsp_read_json_status(coding_lsp_client_t* c,
                                          int64_t              deadline_ms,
                                          const volatile bool* cancel,
                                          int*                 out_status,
                                          char*                err,
                                          size_t               err_cap);
csilk_json_t* coding_lsp_read_json(coding_lsp_client_t* c,
                                   int64_t              deadline_ms,
                                   const volatile bool* cancel,
                                   char*                err,
                                   size_t               err_cap);

/* coding_lsp_async.c */
int           coding_lsp_async_start(coding_lsp_client_t* c);
void          coding_lsp_async_stop(coding_lsp_client_t* c);
csilk_json_t* coding_lsp_async_request(coding_lsp_client_t* c,
                                       const char*          method,
                                       csilk_json_t*        params_owned,
                                       int                  timeout_ms,
                                       const volatile bool* cancel,
                                       char*                err,
                                       size_t               err_cap);
int     coding_lsp_spawn(const coding_lsp_resolved_server_t* spec,
                         const char*                         workspace_root,
                         ai_sandbox_mode_t                   sandbox_mode,
                         bool                                sandbox_enabled,
                         coding_lsp_client_t*                out,
                         char*                               err,
                         size_t                              err_cap);
void    coding_lsp_terminate_child(coding_lsp_client_t* c);

/* coding_lsp_registry.c */
bool coding_lsp_lang_for_path(const char* path, char* out_lang, size_t lang_cap, char* out_key, size_t key_cap);
bool coding_lsp_server_key_for_lang(const char* lang, char* out_lang, size_t lang_cap, char* out_key, size_t key_cap);
void coding_lsp_effective_root(const char* ws_real,
                               const char* resolved_path,
                               const char* server_key,
                               char*       out_root,
                               size_t      out_cap);
int  coding_lsp_resolve_server(const char*                     workspace_root,
                               const char*                     lang_id,
                               const char*                     server_key,
                               const coding_lsp_runtime_cfg_t* cfg,
                               coding_lsp_resolved_server_t*   out,
                               char*                           reason,
                               size_t                          reason_cap);

/* coding_lsp_client.c */
coding_lsp_client_t* coding_lsp_client_create(const coding_lsp_resolved_server_t* spec,
                                              const char*                         workspace_root,
                                              ai_sandbox_mode_t                   sandbox_mode,
                                              const coding_lsp_runtime_cfg_t*     cfg,
                                              const volatile bool*                cancel,
                                              char*                               err,
                                              size_t                              err_cap);
void                 coding_lsp_client_destroy(coding_lsp_client_t* c);
void                 coding_lsp_client_handle_server_message(coding_lsp_client_t* c,
                                                             const csilk_json_t*  msg,
                                                             int64_t              deadline_ms);
int                  coding_lsp_client_notify(coding_lsp_client_t* c,
                                              const char*          method,
                                              csilk_json_t*        params_owned,
                                              int                  timeout_ms,
                                              const volatile bool* cancel);
csilk_json_t*        coding_lsp_client_request(coding_lsp_client_t* c,
                                               const char*          method,
                                               csilk_json_t*        params_owned,
                                               int                  timeout_ms,
                                               const volatile bool* cancel,
                                               char*                err,
                                               size_t               err_cap);
int                  coding_lsp_client_sync_doc(coding_lsp_client_t* c,
                                                const char*          resolved_path,
                                                const char*          language_id,
                                                bool                 force_change,
                                                bool                 send_save,
                                                int                  timeout_ms,
                                                const volatile bool* cancel,
                                                char*                out_uri,
                                                size_t               uri_cap,
                                                char*                err,
                                                size_t               err_cap);

/* coding_lsp_pool.c */
coding_lsp_client_t* coding_lsp_pool_acquire(const char*                         workspace_root,
                                             const coding_lsp_resolved_server_t* spec,
                                             ai_sandbox_mode_t                   sandbox_mode,
                                             bool                                spawn_if_missing,
                                             const volatile bool*                cancel,
                                             char*                               err,
                                             size_t                              err_cap);
void                 coding_lsp_pool_release(coding_lsp_client_t* c);
void                 coding_lsp_pool_discard(coding_lsp_client_t* c);

/* coding_lsp_format.c */
bool          coding_lsp_has_file_ext(const char* path, const char* const* exts, size_t n);
const char*   coding_lsp_symbol_kind_name(int kind);
const char*   coding_lsp_severity_name(int sev);
char*         coding_lsp_read_snippet(const char* abs_path, int line_1based);
csilk_json_t* coding_lsp_format_locations(const char*         workspace_root,
                                          const csilk_json_t* result,
                                          bool                include_snippet);
csilk_json_t* coding_lsp_format_references(const char*         workspace_root,
                                           const csilk_json_t* result,
                                           int                 offset,
                                           int                 max_results,
                                           bool*               out_truncated,
                                           int*                out_total,
                                           char*               spill_path,
                                           size_t              spill_cap);
char*         coding_lsp_extract_hover_text(const csilk_json_t* result);
void          coding_lsp_flatten_doc_symbols(const csilk_json_t* arr,
                                             int                 max_symbols,
                                             csilk_json_t*       out,
                                             bool*               out_truncated);
csilk_json_t* coding_lsp_format_ws_symbols(const char*         workspace_root,
                                           const csilk_json_t* result,
                                           int                 offset,
                                           int                 max_results,
                                           bool*               out_truncated,
                                           int*                out_total);
csilk_json_t* coding_lsp_format_diagnostics_arr(const char*         workspace_root,
                                                const char*         uri,
                                                const csilk_json_t* lsp_diags,
                                                int                 max_items);
csilk_json_t* coding_lsp_format_call_hierarchy(const char*         workspace_root,
                                               const csilk_json_t* calls,
                                               bool                outgoing,
                                               int                 max_results);
int           coding_lsp_count_file_lines(const char* abs_path);
csilk_json_t* coding_lsp_unavailable(const char* action, const char* lang, const char* reason);

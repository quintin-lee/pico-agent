#pragma once

#include "cli/app_server/app_server.h"
#include "cli/config/coding_config.h"
#include "cli/config/coding_config_runtime.h"
#include "cli/session/coding_session.h"
#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_types.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define APP_HOST_IDLE_WORKER_SEC      300
#define APP_HOST_WORKER_CTRL_TO_MS    15000
#define APP_HOST_WORKER_STOP_TO_MS    5000
#define APP_HOST_CANCEL_TO_MS         5000
#define APP_HOST_MAX_WARNINGS         64
#define APP_HOST_MAX_INTERACTIONS     32
#define APP_HOST_CATALOG_VERSION      1
#define AUTOMATION_CATALOG_VERSION    2
#define APP_HOST_MAX_AUTOMATIONS      128
#define APP_HOST_MAX_RUNS             500
#define APP_HOST_MAX_REVIEWS          500
#define APP_HOST_MAX_TEMPLATES        128

typedef struct {
    const char*          argv0;
    const char*          default_cwd;
    const char*          profile;
    const char*          config_path;
    const char*          listen_url;
    bool                 has_sandbox;
    bool                 has_approval;
    ai_sandbox_mode_t    default_sandbox;
    ai_approval_policy_t default_approval;
    bool                 strict_config;
    bool                 ignore_user_config;
    bool                 ignore_rules;
} app_host_opts_t;

typedef struct {
    char    id[64];
    char    connection_id[64];
    char    name[128];
    char    path[PATH_MAX];
    int64_t added_at;
    int64_t last_opened_at;
    int     sort_order;
} th_project_t;

typedef struct {
    char                 connection_id[64];
    char                 thread_id[64];
    bool                 pinned;
    bool                 has_section_id;
    char                 section_id[64];
    bool                 archived;
    int64_t              last_viewed_at;
    int                  sort_order;
    bool                 has_sandbox;
    ai_sandbox_mode_t    sandbox;
    bool                 has_approval;
    ai_approval_policy_t approval;
} th_entry_t;

typedef struct {
    char    filename[128];
    char    thread_id[64];
    char    title[128];
    char    preview[256];
    char    workspace_root[PATH_MAX];
    char    provider[64];
    char    model[128];
    char    git_branch[128];
    char    git_commit[48];
    char    forked_from[64];
    char    ext_section_id[64];
    int64_t created_at;
    int64_t updated_at;
    int     message_count;
    int     total_tokens;
    int64_t sess_mtime_ns;
    int64_t sess_size;
    int64_t ext_mtime_ns;
    int64_t ext_size;
} th_session_cache_t;

typedef enum {
    TH_WORKER_STARTING = 0,
    TH_WORKER_IDLE,
    TH_WORKER_RUNNING,
    TH_WORKER_WAITING_APPROVAL,
    TH_WORKER_WAITING_INPUT,
    TH_WORKER_STOPPING
} th_worker_state_t;

typedef enum {
    TH_INTERACT_APPROVAL = 1,
    TH_INTERACT_INPUT = 2,
    TH_INTERACT_ELICIT = 3
} th_interact_kind_t;

typedef struct {
    bool               active;
    th_interact_kind_t kind;
    char               request_id[96];
    char               worker_req_id[96];
    bool               worker_req_is_num;
    int64_t            worker_req_num;
} th_interact_t;

typedef struct th_pending_rpc_s {
    uint64_t                   id;
    bool                       done;
    bool                       is_error;
    int                        err_code;
    char                       err_msg[256];
    csilk_json_t*              result;
    pthread_mutex_t            lock;
    pthread_cond_t             cond;
    struct th_pending_rpc_s*   next;
} th_pending_rpc_t;

typedef struct th_notif_node_s {
    char*                   method;
    csilk_json_t*           params;
    struct th_notif_node_s* next;
} th_notif_node_t;

typedef struct th_worker_s {
    struct thread_host_s* host;
    char                  thread_id[64];
    char                  cwd[PATH_MAX];
    ai_sandbox_mode_t     sandbox;
    ai_approval_policy_t  approval;
    pid_t                 pid;
    int                   stdin_fd;
    int                   stdout_fd;
    pthread_t             reader_thread;
    bool                  reader_started;
    pthread_mutex_t       write_lock;
    pthread_mutex_t       state_lock;
    pthread_cond_t        turn_done_cond;
    th_worker_state_t     state;
    int64_t               last_active_ms;
    int                   inflight_ctrl_ops;
    bool                  turn_start_pending;
    bool                  turn_had_error;
    bool                  last_turn_error;
    bool                  exited;
    bool                  stopping;
    char                  active_turn_id[64];
    th_notif_node_t*      buf_head;
    th_notif_node_t*      buf_tail;
    th_interact_t         interactions[APP_HOST_MAX_INTERACTIONS];
    uint64_t              next_rpc_id;
    th_pending_rpc_t*     pending_rpcs;
    int                   context_tokens;
    int                   context_window;
    int                   context_pct;
    int                   compact_count;
    bool                  has_context_stats;
    int                   ref_count;
    struct th_worker_s*   next;
} th_worker_t;

typedef struct {
    char    id[64];
    char    name[128];
    char    project_path[PATH_MAX];
    char    schedule_kind[16];   /* cron | interval | once */
    char    schedule_expr[256];
    char    schedule_tz[32];
    char    prompt[2048];
    char    skills[512];         /* comma-separated */
    char    thread_template_id[64];
    char    worktree_mode[16];   /* project | dedicated */
    char    worktree_name[64];
    bool    worktree_auto_cleanup;
    char    model[128];
    bool    enabled;
    int64_t next_run_ms;
    int64_t last_run_ms;
} th_automation_t;

typedef struct {
    char    id[64];
    char    automation_id[64];
    int64_t started_ms;
    int64_t finished_ms;
    char    status[16];          /* pending | running | done | failed | skipped | cancelled */
    char    thread_id[64];
    char    worktree_name[64];
    bool    worktree_removed;
    char    summary[512];
    char    error[256];
} th_run_t;

typedef struct {
    char    id[64];
    char    automation_id[64];
    char    run_id[64];
    char    thread_id[64];
    char    title[128];
    char    content[2048];
    int64_t created_ms;
    char    status[16];          /* pending | approved | rejected | skipped */
    int64_t resolved_ms;
} th_review_t;

typedef struct {
    char    id[64];
    char    name[128];
    char    project_path[PATH_MAX];
    char    system_prompt[2048];
    char    first_prompt[2048];
    char    worktree_mode[16];
    char    worktree_name[64];
    char    model[128];
    int64_t created_at_ms;
} th_template_t;

typedef struct {
    char             run_id[64];
    char             automation_id[64];
    char             thread_id[64];
    char             worktree_name[64];
    bool             auto_cleanup;
} th_auto_run_ctx_t;

typedef struct thread_host_s {
    pthread_mutex_t      lock;
    pthread_mutex_t      stdout_lock;
    pthread_cond_t       idle_cond;
    app_host_opts_t      opts;
    char                 self_bin[PATH_MAX];
    char                 pico_home[PATH_MAX];
    char                 desktop_dir[PATH_MAX];
    char                 sessions_dir[PATH_MAX];
    int64_t              idle_timeout_ms;
    int                  transport_write_fd;
    bool                 transport_is_ws;
    bool                 shutdown_requested;
    unsigned             seq;
    unsigned             elicit_seq;
    th_project_t*        projects;
    size_t               project_count;
    size_t               project_cap;
    th_entry_t*          entries;
    size_t               entry_count;
    size_t               entry_cap;
    th_session_cache_t*  cache;
    size_t               cache_count;
    size_t               cache_cap;
    char*                warnings[APP_HOST_MAX_WARNINGS];
    size_t               warning_count;
    th_worker_t*         workers;
    pthread_t            idle_thread;
    bool                 idle_thread_started;
    void*                terminals;
    size_t               terminal_count;
    pthread_t            term_thread;
    bool                 term_thread_started;
    pthread_cond_t       term_cond;
    th_automation_t*     automations;
    size_t               automation_count;
    th_run_t*            runs;
    size_t               run_count;
    th_review_t*         reviews;
    size_t               review_count;
    th_template_t*       templates;
    size_t               template_count;
    th_auto_run_ctx_t*   auto_runs;
    size_t               auto_run_count;
    pthread_t            scheduler_thread;
    bool                 scheduler_started;
    pthread_cond_t       sched_cond;
    int64_t              heartbeat_interval_ms;
    int64_t              last_heartbeat_ms;
    bool                 automations_loaded;
} thread_host_t;

/* thread_host.c */
int64_t       th_now_ms(void);
/**
 * @brief Append a host-level warning. The caller must hold h->lock on every
 *        path where the host is running (RPC dispatch, scheduler tick, worker
 *        callbacks). Catalog load paths run single-threaded before the
 *        scheduler starts and are the only lock-free callers; do not add new
 *        ones, or the warning list races with host_info readers.
 */
void          th_add_warning(thread_host_t* h, const char* msg);
void          th_send_notification(thread_host_t* h, const char* method, csilk_json_t* params);
void          th_send_result(thread_host_t* h, const csilk_json_t* id_node, csilk_json_t* result);
void          th_send_error(thread_host_t* h, const csilk_json_t* id_node, int code, const char* msg);
const char*   th_runtime_name(th_worker_state_t st, bool last_turn_error);
void          th_trim_inplace(char* s);
int           pico_app_server_run_thread_host(const app_host_opts_t* opts);

/* thread_host_policy.c */
bool          th_parse_sandbox_strict(const char* s, ai_sandbox_mode_t* out);
bool          th_parse_approval_strict(const char* s, ai_approval_policy_t* out);
bool          th_resolve_effective_policy(thread_host_t*        h,
                                          const char*           project_path,
                                          bool                  has_cat_sb,
                                          ai_sandbox_mode_t     cat_sb,
                                          bool                  has_cat_ap,
                                          ai_approval_policy_t  cat_ap,
                                          ai_sandbox_mode_t*    out_sb,
                                          ai_approval_policy_t* out_ap,
                                          bool*                 out_cat_clamped,
                                          char*                 warn_buf,
                                          size_t                warn_cap);
bool          th_check_session_file_safe(const char* sessions_dir,
                                         const char* filename,
                                         char*       out_full,
                                         size_t      full_cap,
                                         char*       err_buf,
                                         size_t      err_cap);
int           th_write_json_atomic(const char* path, const csilk_json_t* doc);

/* thread_host_catalog.c */
int           th_catalog_load(thread_host_t* h);
int           th_catalog_save_projects(thread_host_t* h);
int           th_catalog_save_entries(thread_host_t* h);
void          th_catalog_free(thread_host_t* h);
th_project_t* th_find_project_by_id_locked(thread_host_t* h, const char* project_id);
th_project_t* th_find_project_by_path_locked(thread_host_t* h, const char* canon_path);
th_project_t* th_find_project_for_cwd_locked(thread_host_t* h, const char* cwd);
th_project_t* th_ensure_project_locked(thread_host_t* h, const char* canon_path, const char* opt_name, bool* out_created);
th_entry_t*   th_find_entry_locked(thread_host_t* h, const char* thread_id);
th_entry_t*   th_upsert_entry_locked(thread_host_t* h, const char* thread_id);
void          th_remove_entry_locked(thread_host_t* h, const char* thread_id);
void          th_refresh_session_cache_locked(thread_host_t* h, bool force_all);
void          th_invalidate_session_cache_locked(thread_host_t* h, const char* thread_id);
csilk_json_t* th_project_to_json(const th_project_t* p);
csilk_json_t* th_entry_to_json(const th_entry_t* e);

/* thread_host_catalog_json.c: legacy JSON catalog handling (degraded mode
 * when the SQLite store is unavailable) + shared per-item appliers. */
void          th_catalog_apply_project_item(thread_host_t* h, const csilk_json_t* it);
void          th_catalog_apply_entry_item(thread_host_t* h, const csilk_json_t* val);
int           th_catalog_load_json_files(thread_host_t*    h,
                                         const char*      proj_path,
                                         const char*      ent_path,
                                         bool*            out_need_bootstrap);
void          th_handle_host_info(thread_host_t* h, const csilk_json_t* id_node);
void          th_handle_project_list(thread_host_t* h, const csilk_json_t* id_node);
void          th_handle_project_add(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_project_rename(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_project_touch(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_project_remove(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_meta_get(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_meta_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_meta_set(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);

/* thread_host_worker.c */
th_worker_t*  th_worker_find_retain(thread_host_t* h, const char* thread_id);
void          th_worker_release(th_worker_t* w);
int           th_worker_ensure(thread_host_t* h,
                               const char*    thread_id,
                               const char*    cwd,
                               th_worker_t**  out_worker,
                               char*          err_buf,
                               size_t         err_cap);
int           th_worker_rpc(th_worker_t*   w,
                            const char*    method,
                            csilk_json_t*  params,
                            int            timeout_ms,
                            csilk_json_t** out_result,
                            int*           out_err_code,
                            char*          err_buf,
                            size_t         err_cap);
int           th_worker_write_json(th_worker_t* w, csilk_json_t* msg);
int           th_worker_send_response(th_worker_t* w,
                                      bool         is_num,
                                      int64_t      id_num,
                                      const char*  id_str,
                                      csilk_json_t* result);
void          th_worker_stop_detach(thread_host_t* h, const char* thread_id, int timeout_ms);
void          th_worker_stop_all(thread_host_t* h, int timeout_ms);
void          th_worker_kill_now(th_worker_t* w);
void          th_worker_flush_buffered_notifs(th_worker_t* w, bool emit);
void          th_worker_process_notification(th_worker_t* w, const char* method, csilk_json_t* params);
void*         th_worker_reader_main(void* arg);
void*         th_idle_eviction_main(void* arg);

/* thread_host_threads.c */
csilk_json_t* th_build_thread_json(thread_host_t* h, const th_session_cache_t* sc, const th_entry_t* e, const char* proj_id, const char* runtime);
void          th_emit_thread_updated(thread_host_t* h, const char* thread_id, csilk_json_t* patch);
void          th_handle_thread_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_thread_start(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_thread_read(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_thread_resume(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_thread_fork(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_thread_name_set(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_thread_archive(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params, bool archive);
void          th_handle_thread_delete(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_section_rpc(thread_host_t* h, const csilk_json_t* id_node, const char* method, const csilk_json_t* params);

/* thread_host_turns.c */
void          th_handle_turn_start(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_turn_steer(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_turn_cancel(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_approval_respond(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_input_respond(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void          th_handle_elicitation_respond(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);

/* thread_host_automations.c */
int           backup_corrupt_file(thread_host_t* h, const char* path, const char* label);
int           th_automation_catalog_load(thread_host_t* h);
int           th_automation_catalog_save_runs(thread_host_t* h);
void          th_automation_catalog_shutdown(thread_host_t* h);
void          th_automation_catalog_free(thread_host_t* h);
void*         th_scheduler_main(void* arg);
void          th_scheduler_on_turn_done(thread_host_t* h, const char* thread_id, bool had_error);
void          th_automation_kick_scheduler(thread_host_t* h);
int64_t       th_cron_next_after(const char* expr, int64_t after_ms, bool* ok);
int64_t       th_schedule_next_after(const char* kind, const char* expr, const char* tz,
                                     int64_t after_ms, bool* ok);
/* thread_host_automations_rpc.c */
bool          th_dispatch_automation_request(thread_host_t* h, const csilk_json_t* id_node,
                                             const char* method, const csilk_json_t* params);
/* thread_host_repo.c / thread_host_terminal.c / thread_host_ext.c */
bool          th_dispatch_repo_request(thread_host_t* h, const csilk_json_t* id_node, const char* method, const csilk_json_t* params);
bool          th_dispatch_ext_request(thread_host_t* h, const csilk_json_t* id_node, const char* method, const csilk_json_t* params);
void          th_terminal_stop_all(thread_host_t* h);

#pragma once

#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/subagent/coding_subagent_shared.h"

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define SA_LOG_CAP         (32 * 1024)
#define SA_STEER_CAP       4096
#define SA_MAX_FORK_MSGS   12
#define SA_DEFAULT_WAIT_MS 120000
#define SA_MAX_WAIT_MS     300000
#define SA_MIN_WAIT_MS     100

typedef struct {
    bool                     used;
    bool                     has_thread;
    bool                     thread_exited;
    bool                     closing;
    int                      active_exec_count;
    pthread_t                thread;
    atomic_bool              cancel_flag;
    volatile bool            cancel_requested;
    char                     agent_id[32];
    char                     role[64];
    char                     nickname[64];
    char                     parent_agent_id[32];
    char                     task_preview[256];
    char                     workspace_root[PATH_MAX];
    char                     base_workspace_root[PATH_MAX];
    char*                    extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t                   extra_writable_dir_count;
    ai_sandbox_mode_t        sandbox_mode;
    ai_approval_policy_t     approval_policy;
    unsigned                 execution_policy;
    char                     provider_id[64];
    char                     model_name[128];
    char                     reasoning_effort[16];
    char                     allowed_tools[512];
    char                     disallowed_tools[512];
    char                     system_prompt[4096];
    bool                     enable_web_search;
    bool                     downgraded;
    bool                     auto_routed_role;
    bool                     is_worktree;
    char                     worktree_path[PATH_MAX];
    char                     worktree_diff_stat[512];
    int64_t                  user_id;
    int                      depth;
    int                      max_depth;
    int                      max_turns;
    coding_subagent_status_t status;
    int                      turns_completed;
    int                      iterations_done;
    int                      tool_calls_count;
    int                      prompt_tokens;
    int                      completion_tokens;
    int                      total_tokens;
    double                   total_cost;
    char                     current_tool[64];
    char                     error[256];
    int64_t                  started_at;
    int64_t                  updated_at;
    int64_t                  finished_at;
    csilk_json_t*            history;
    char*                    last_summary;
    char*                    log_buf;
    size_t                   log_len;
    char                     pending_steer[SA_STEER_CAP];
    bool                     has_pending_steer;
    unsigned                 generation;
} subagent_slot_t;

typedef struct {
    int      slot_idx;
    unsigned generation;
} subagent_thread_arg_t;

typedef struct {
    int                  slot_idx;
    unsigned             generation;
    bool                 is_sync;
    const volatile bool* sync_cancel_token;
    const char*          sync_tool_call_id;
    void (*sync_on_output_chunk)(const char* call_id,
                                 const char* stream,
                                 const char* chunk,
                                 void*       udata);
    void (*sync_on_file_diff)(const char* call_id,
                              const char* path,
                              const char* diff_text,
                              void*       udata);
    void* sync_cb_udata;
} subagent_cb_ctx_t;


typedef struct {
    int                  slot_idx;
    unsigned             gen;
    const volatile bool* sync_cancel_token;
    const char*          sync_tool_call_id;
    void (*sync_on_output_chunk)(const char*, const char*, const char*, void*);
    void (*sync_on_file_diff)(const char*, const char*, const char*, void*);
    void* sync_cb_udata;
    bool  done;
} subagent_sync_thread_arg_t;



extern pthread_mutex_t             g_coding_sa_lock;
extern pthread_cond_t              g_coding_sa_cond;
extern subagent_slot_t             g_coding_sa_slots[CODING_SUBAGENT_MAX_SLOTS];
extern unsigned                    g_coding_sa_next_gen;
extern int                         g_coding_sa_max_concurrent;
extern int                         g_coding_sa_max_depth;
extern int                         g_coding_sa_default_max_turns;
extern int                         g_coding_sa_job_max_runtime_sec;

int64_t coding_sa_now_unix(void);
void    coding_sa_emit_event(const char* event_type, const coding_subagent_info_t* info, const char* detail);
void    coding_sa_make_task_preview(const char* task, char* out, size_t cap);
void    coding_sa_slot_snapshot_info_locked(const subagent_slot_t* s, coding_subagent_info_t* out);
void    coding_sa_slot_append_log_locked(subagent_slot_t* s, const char* line);
void    coding_sa_slot_free_contents_locked(subagent_slot_t* s,
                                            char*            out_rm_base,
                                            size_t           base_cap,
                                            char*            out_rm_wt,
                                            size_t           wt_cap);
int     coding_sa_find_slot_by_id_locked(const char* agent_id);
void    coding_sa_join_slot_thread_unlocked(int idx, unsigned expected_gen);
void    coding_sa_make_abs_deadline(struct timespec* ts, int timeout_ms);
bool    coding_sa_timespec_is_reached(const struct timespec* now, const struct timespec* deadline);
void    coding_sa_make_wait_slice(struct timespec* slice, const struct timespec* deadline, long slice_ms);
bool    coding_sa_create_worktree(const char* base_ws, char* out_wt_path, size_t cap);
void    coding_sa_remove_worktree(const char* base_ws, const char* wt_path);
void    coding_sa_run_turn(int                  slot_idx,
                           unsigned             gen,
                           bool                 is_sync,
                           const volatile bool* sync_cancel_token,
                           const char*          sync_tool_call_id,
                           void (*sync_on_output_chunk)(const char*, const char*, const char*, void*),
                           void (*sync_on_file_diff)(const char*, const char*, const char*, void*),
                           void* sync_cb_udata);
void*   coding_sa_worker_thread(void* arg);
void*   coding_sa_sync_worker_thread(void* raw);

bool    coding_sa_resolve_subagent_cwd(const char* base_ws, const char* req_cwd, char* out_ws, size_t out_cap);
bool    coding_sa_should_evict_slot_locked(int idx);
int     coding_sa_alloc_slot_locked(int* out_evict_idx, unsigned* out_evict_gen);
extern unsigned g_coding_sa_next_seq;

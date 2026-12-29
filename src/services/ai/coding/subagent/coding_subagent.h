#pragma once

#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_types.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CODING_SUBAGENT_MAX_SLOTS              16
#define CODING_SUBAGENT_DEFAULT_MAX_CONCURRENT 4
#define CODING_SUBAGENT_DEFAULT_MAX_DEPTH      1
#define CODING_SUBAGENT_DEFAULT_MAX_TURNS      10

typedef enum {
    CODING_SUBAGENT_RUNNING = 0,
    CODING_SUBAGENT_COMPLETED = 1,
    CODING_SUBAGENT_FAILED = 2,
    CODING_SUBAGENT_CANCELLED = 3
} coding_subagent_status_t;

const char* coding_subagent_status_to_string(coding_subagent_status_t st);

typedef enum {
    CODING_SUBAGENT_AUTO_OFF = 0,
    CODING_SUBAGENT_AUTO_BALANCED = 1,   /* canonical string: "auto" */
    CODING_SUBAGENT_AUTO_AGGRESSIVE = 2  /* canonical string: "aggressive" */
} coding_subagent_auto_mode_t;

const char*                 coding_subagent_auto_mode_to_string(coding_subagent_auto_mode_t mode);
coding_subagent_auto_mode_t coding_subagent_auto_mode_from_string(const char* s);
bool                        coding_subagent_auto_mode_is_valid(const char* s);
void                        coding_subagent_set_auto_mode(coding_subagent_auto_mode_t mode);
coding_subagent_auto_mode_t coding_subagent_get_auto_mode(void);

typedef enum {
    CODING_SUBAGENT_STRATEGY_DIRECT = 0,
    CODING_SUBAGENT_STRATEGY_DELEGATE_SYNC = 1,
    CODING_SUBAGENT_STRATEGY_SPAWN_PARALLEL = 2
} coding_subagent_strategy_t;

const char* coding_subagent_strategy_to_string(coding_subagent_strategy_t st);

typedef struct {
    bool                       should_delegate;
    coding_subagent_strategy_t strategy;
    int                        confidence; /* 0..100 */
    char                       recommended_role[64];
    char                       secondary_role[64];
    ai_sandbox_mode_t          recommended_mode;
    bool                       write_capable;
    bool                       fork_context;
    char                       matched_signals[256];
    char                       reason[384];
} coding_subagent_route_t;

typedef struct {
    const char*                 workspace_root;
    const char*                 user_prompt;
    ai_sandbox_mode_t           parent_sandbox;
    ai_approval_policy_t        parent_approval;
    coding_subagent_auto_mode_t auto_mode;
    size_t                      history_msg_count;
    size_t                      estimated_context_tokens;
    int                         context_window;
    int                         subagent_depth;
} coding_subagent_route_input_t;

typedef struct {
    char              name[64];
    char              description[512];
    char              when_to_use[384];
    char              triggers[384];
    bool              auto_invoke;
    ai_sandbox_mode_t mode;
    bool              has_mode;
    char              model[128];
    char              reasoning_effort[16];
    int               max_turns;
    char              tools[512];
    char              disallowed_tools[512];
    char              system_prompt[4096];
    char              source[32]; /* "builtin" | "workspace" | "user" */
    char              path[PATH_MAX];
} coding_subagent_def_t;

typedef struct {
    char                     agent_id[32];
    char                     role[64];
    char                     nickname[64];
    char                     parent_agent_id[32];
    char                     task_preview[256];
    char                     workspace_root[PATH_MAX];
    ai_sandbox_mode_t        sandbox_mode;
    char                     provider_id[64];
    char                     model_name[128];
    char                     reasoning_effort[16];
    coding_subagent_status_t status;
    int                      depth;
    int                      max_turns;
    int                      turns_completed;
    int                      iterations_done;
    int                      tool_calls_count;
    int                      prompt_tokens;
    int                      completion_tokens;
    int                      total_tokens;
    double                   total_cost;
    char                     current_tool[64];
    char                     error[256];
    bool                     downgraded;
    bool                     auto_routed_role;
    char                     worktree_path[PATH_MAX];
    char                     worktree_diff_stat[512];
    int64_t                  started_at;
    int64_t                  updated_at;
    int64_t                  finished_at;
} coding_subagent_info_t;

typedef struct {
    int                  user_id;
    const char*          task;
    const char*          role;
    const char*          nickname;
    const char*          mode;
    const char*          workspace_root;
    const char*          cwd;
    const char* const*   extra_writable_dirs;
    size_t               extra_writable_dir_count;
    ai_sandbox_mode_t    parent_sandbox;
    ai_approval_policy_t parent_approval;
    unsigned             execution_policy;
    const char*          parent_agent_id;
    int                  parent_depth;
    int                  max_depth_override;
    int                  max_turns;
    const char*          provider_id;
    const char*          model_name;
    const char*          parent_model_name;
    const char*          reasoning_effort;
    const char*          tools_override;
    bool                 enable_web_search;
    bool                 background;
    bool                 fork_context;
    bool                 use_worktree;
    const csilk_json_t*  parent_messages;
    /* Sync-only fields: NEVER used when background == true */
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
} coding_subagent_spawn_opts_t;

typedef void (*coding_subagent_event_cb)(const char*                   event_type,
                                         const coding_subagent_info_t* info,
                                         const char*                   detail,
                                         void*                         udata);

void coding_subagent_set_event_callback(coding_subagent_event_cb cb, void* udata);

void coding_subagent_set_limits(int max_concurrent, int max_depth, int default_max_turns);
void coding_subagent_get_limits(int* out_max_concurrent,
                                int* out_max_depth,
                                int* out_default_max_turns);
void coding_subagent_set_job_max_runtime(int seconds);
int  coding_subagent_get_job_max_runtime(void);

size_t coding_subagent_discover_defs(const char*            workspace_root,
                                     coding_subagent_def_t* out,
                                     size_t                 max_items);

bool coding_subagent_find_def(const char*            workspace_root,
                              const char*            name,
                              coding_subagent_def_t* out);

void coding_subagent_route_task(const coding_subagent_route_input_t* in,
                                coding_subagent_route_t*             out);

bool coding_subagent_infer_role(const char*          workspace_root,
                                const char*          task_text,
                                ai_sandbox_mode_t    parent_sandbox,
                                ai_approval_policy_t parent_approval,
                                char*                out_role,
                                size_t               role_cap);

char* coding_subagent_build_l1_prompt(const char* workspace_root);

char* coding_subagent_build_l1_prompt_ex(const char*                 workspace_root,
                                         coding_subagent_auto_mode_t auto_mode,
                                         ai_sandbox_mode_t           parent_sandbox,
                                         ai_approval_policy_t        parent_approval);

char* coding_subagent_build_routing_hint(const coding_subagent_route_input_t* in,
                                         const coding_subagent_route_t*       route);

int coding_subagent_create_def_file_ex(const char*       workspace_root,
                                       bool              workspace_scope,
                                       const char*       name,
                                       const char*       description,
                                       const char*       when_to_use,
                                       const char*       triggers,
                                       ai_sandbox_mode_t mode,
                                       char*             out_path,
                                       size_t            path_cap,
                                       char*             err_buf,
                                       size_t            err_cap);

int coding_subagent_create_def_file(const char*       workspace_root,
                                    bool              workspace_scope,
                                    const char*       name,
                                    const char*       description,
                                    ai_sandbox_mode_t mode,
                                    char*             out_path,
                                    size_t            path_cap,
                                    char*             err_buf,
                                    size_t            err_cap);

int coding_subagent_spawn(const coding_subagent_spawn_opts_t* opts,
                          coding_subagent_info_t*             out_info,
                          char**                              out_summary,
                          char*                               err_buf,
                          size_t                              err_cap);

int coding_subagent_send_ex(const char*             agent_id,
                            const char*             message,
                            bool                    interrupt,
                            bool                    wait,
                            int                     timeout_ms,
                            coding_subagent_info_t* out_info,
                            char**                  out_summary,
                            bool*                   out_steered,
                            const volatile bool*    cancel_token,
                            char*                   err_buf,
                            size_t                  err_cap);

int coding_subagent_send_cancel(const char*             agent_id,
                                const char*             message,
                                bool                    wait,
                                int                     timeout_ms,
                                coding_subagent_info_t* out_info,
                                char**                  out_summary,
                                bool*                   out_steered,
                                const volatile bool*    cancel_token,
                                char*                   err_buf,
                                size_t                  err_cap);

int coding_subagent_send(const char*             agent_id,
                         const char*             message,
                         bool                    wait,
                         int                     timeout_ms,
                         coding_subagent_info_t* out_info,
                         char**                  out_summary,
                         bool*                   out_steered,
                         char*                   err_buf,
                         size_t                  err_cap);

int coding_subagent_wait_cancel(const char* const*      agent_ids,
                                size_t                  id_count,
                                bool                    wait_all,
                                int                     timeout_ms,
                                coding_subagent_info_t* out_infos,
                                char**                  out_summaries,
                                size_t                  max_items,
                                size_t*                 out_count,
                                bool*                   out_timed_out,
                                const volatile bool*    cancel_token,
                                char*                   err_buf,
                                size_t                  err_cap);

int coding_subagent_wait(const char* const*      agent_ids,
                         size_t                  id_count,
                         bool                    wait_all,
                         int                     timeout_ms,
                         coding_subagent_info_t* out_infos,
                         char**                  out_summaries,
                         size_t                  max_items,
                         size_t*                 out_count,
                         bool*                   out_timed_out,
                         char*                   err_buf,
                         size_t                  err_cap);

size_t coding_subagent_list(coding_subagent_info_t* out_infos, size_t max_items);

int coding_subagent_get(const char*             agent_id,
                        coding_subagent_info_t* out_info,
                        char**                  out_summary,
                        char**                  out_log);

int coding_subagent_resume(const char*             agent_id,
                           coding_subagent_info_t* out_info,
                           char*                   err_buf,
                           size_t                  err_cap);

int coding_subagent_cancel(const char* agent_id_or_all, char* err_buf, size_t err_cap);
int coding_subagent_close(const char* agent_id_or_all, char* err_buf, size_t err_cap);
void coding_subagent_shutdown_all(void);

#ifdef __cplusplus
}
#endif

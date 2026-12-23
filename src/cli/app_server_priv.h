#pragma once

#include "cli/app_server.h"
#include "cli/coding_config.h"
#include "cli/coding_session.h"
#include "services/ai/coding/coding_subagent.h"
#include "services/ai/coding/coding_types.h"
#include "services/ai/model/vision.h"
#include "services/ai/runtime/loop.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>

#define APP_MAX_PENDING_APPROVALS 16

typedef struct {
    bool                   active;
    bool                   resolved;
    char                   request_id[64];
    ai_approval_decision_t decision;
    char                   feedback[512];
} pending_approval_t;

typedef struct app_server_s app_server_t;

struct app_server_s {
    pthread_mutex_t stdout_lock;
    pthread_mutex_t state_lock;
    pthread_cond_t  approval_cond;
    pthread_cond_t  rpc_workers_cond;
    int             active_rpc_workers;

    char                 session_id[64];
    char                 session_title[128];
    char                 workspace_root[PATH_MAX];
    char                 extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t               extra_writable_dir_count;
    char                 profile[64];
    pico_coding_config_t coding_cfg;
    ai_sandbox_mode_t    sandbox;
    ai_approval_policy_t approval;
    bool                 enable_web_search;
    bool                 shutdown_requested;

    bool                 turn_running;
    pthread_t            turn_thread;
    volatile bool        turn_cancel;
    csilk_json_t*        history;
    int                  last_prompt_tokens;
    int                  compact_count;
    char                 active_plan_json[4096];
    pico_undo_stack_t    undo_stack;
    ai_approval_session_cache_t approval_cache;
    pending_approval_t   approvals[APP_MAX_PENDING_APPROVALS];
    char                 steer_buf[4096];
    bool                 steer_pending;
    bool                 input_active;
    bool                 input_resolved;
    bool                 input_cancelled;
    char                 input_request_id[64];
    char                 input_answers_json[4096];
};


typedef struct {
    app_server_t* srv;
    char          session_id[64];
    char*         prompt;
    char          image_paths[AI_VISION_MAX_IMAGES][PATH_MAX];
    size_t        image_count;
    char          provider[64];
    char          model[128];
    char          reasoning_effort[16];
    bool          enable_thinking;
    bool          enable_web_search;
    bool          had_patch_success;
    char          workspace_root[PATH_MAX];
    char          extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t        extra_writable_dir_count;
    ai_sandbox_mode_t    sandbox;
    ai_approval_policy_t approval;
    char*         accumulated;
    size_t        acc_len;
    size_t        acc_cap;
} app_srv_turn_job_t;

void app_srv_fill_turn_callbacks(ai_runtime_callbacks_t* out_cbs);
void app_srv_send_notification(app_server_t* srv, const char* method, csilk_json_t* params);
void app_srv_send_result_with_id(app_server_t* srv, const csilk_json_t* id_node, csilk_json_t* result);
void app_srv_send_error_with_id(app_server_t* srv, const csilk_json_t* id_node, int code, const char* message);
const char* app_srv_effective_sandbox_backend(ai_sandbox_mode_t sb);
void app_srv_emit_session_compacted(app_server_t* srv, const char* session_id, const char* trigger, const char* strategy, size_t msgs_compacted, size_t tok_before, size_t tok_after, const char* summary);
void app_srv_on_subagent_event(const char* event_type, const coding_subagent_info_t* info, const char* detail, void* udata);
void app_srv_handle_initialize(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_workspace_set(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_git_diff(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_turn_start(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_turn_cancel(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_approval_respond(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_session_reset(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_session_list(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_session_resume(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_session_fork(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_skills_list(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_mcp_list(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_config_read(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_config_update(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_config_trust(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_doctor_run(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_session_search(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_session_export(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_mcp_add(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_mcp_remove(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_session_checkpoints(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_session_rewind(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_exec_policy_check(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_mcp_toggle(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_mcp_test(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_features_list(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_features_update(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_hooks_list(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_sandbox_status(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_model_list(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_command_exec(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_session_compact(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_session_undo(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_process_list(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_process_stop(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_subagent_list(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_subagent_route(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_subagent_set_auto_mode(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_subagent_defs(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_subagent_get(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_subagent_spawn(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_subagent_send(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_subagent_cancel(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_subagent_close(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_prompts_list(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_session_rename(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_session_delete(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_turn_steer(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_input_respond(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_workspace_files(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_mcp_resources(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_mcp_read_resource(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_exec_policy_list(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_exec_policy_add(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_exec_policy_remove(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_review_start(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_worktree_list(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_worktree_create(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_worktree_diff(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_worktree_apply(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_worktree_merge(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_worktree_remove(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_worktree_clean(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_memories_list(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_memories_save(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_memories_delete(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_memories_clear(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);

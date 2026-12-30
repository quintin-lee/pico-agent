#pragma once

#include "cli/app_server/app_server.h"
#include "cli/config/coding_config.h"
#include "cli/config/coding_config_runtime.h"
#include "cli/session/coding_session.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/coding/context/coding_git_intent.h"
#include "services/ai/model/vision.h"
#include "services/ai/runtime/loop.h"

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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
    _Atomic int     ref_count;
    uint64_t        session_gen;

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
    volatile bool        shutdown_requested;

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

    /* Bidirectional MCP elicitation slot */
    bool                 elicit_active;
    bool                 elicit_resolved;
    char                 elicit_req_id[64];
    char                 elicit_response_json[8192];
    unsigned             elicit_seq;

    /* fs/watch inotify registry */
    int                  fs_inotify_fd;
    pthread_t            fs_watch_thread;
    bool                 fs_watch_thread_started;
    bool                 fs_watch_stop;
    struct {
        bool active;
        int  wd;
        char watch_id[128];
        char path[PATH_MAX];
    } fs_watches[32];

    /* Output fd for stdio, unix socket, or WebSocket transport */
    int                  transport_write_fd;
    bool                 transport_is_ws;
    bool                 strict_config;
    bool                 ignore_user_config;
    bool                 ignore_rules;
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
    char          personality[24];
    bool          enable_thinking;
    bool          enable_web_search;
    bool          had_patch_success;
    coding_git_intent_pending_t pending_git;
    char          workspace_root[PATH_MAX];
    char          extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t        extra_writable_dir_count;
    ai_sandbox_mode_t      sandbox;
    ai_approval_policy_t   approval;
    pico_task_limits_cfg_t task_limits;
    int                    max_turns;
    int                    context_window;
    int                    auto_compact_pct;
    bool                   subagents_enabled;
    bool                   memories_enabled;
    char                   subagent_auto_mode[16];
    char                   fallback_model[128];
    char*                  accumulated;
    size_t        acc_len;
    size_t        acc_cap;
    csilk_json_t* done_payload;
} app_srv_turn_job_t;

void app_srv_retain(app_server_t* srv);
void app_srv_release(app_server_t* srv);
void app_srv_fill_turn_callbacks(ai_runtime_callbacks_t* out_cbs);
void app_srv_send_notification(app_server_t* srv, const char* method, csilk_json_t* params);
void app_srv_send_result_with_id(app_server_t* srv, const csilk_json_t* id_node, csilk_json_t* result);
void app_srv_send_error_with_id(app_server_t* srv, const csilk_json_t* id_node, int code, const char* message);
const char* app_srv_effective_sandbox_backend(ai_sandbox_mode_t sb);
bool app_srv_dispatch_request(app_server_t* srv, const csilk_json_t* req);
void app_srv_emit_session_compacted(app_server_t* srv, const char* session_id, const char* trigger, const char* strategy, size_t msgs_compacted, size_t tok_before, size_t tok_after, const char* summary);
void app_srv_on_subagent_event(const char* event_type, const coding_subagent_info_t* info, const char* detail, void* udata);
void          pico_asrv_cfg_reload_into_srv(app_server_t* srv);
bool          app_srv_validate_add_dirs(app_server_t*       srv,
                                        const csilk_json_t* add_dirs,
                                        char                out_dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX],
                                        size_t*             out_count,
                                        char*               err_buf,
                                        size_t              err_cap);
bool          pico_asrv_cfg_apply_dotted_edit(csilk_json_t* doc, const char* key_path, const csilk_json_t* val);
bool          pico_asrv_cfg_apply_dotted_edit_ex(csilk_json_t* doc, const char* key_path, const csilk_json_t* val, bool upsert);
bool          pico_asrv_cfg_check_requirements(app_server_t* srv, char* err_buf, size_t err_cap);
bool          pico_asrv_cfg_resolve_write_path(app_server_t* srv, const char* requested, char* out, size_t cap);
void          pico_asrv_cfg_compute_version_str(const csilk_json_t* doc, char* out, size_t cap);
csilk_json_t* pico_asrv_build_providers_json(ai_config_t* cfg);
csilk_json_t* pico_asrv_build_features_json_locked(const app_server_t* srv);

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
void app_srv_handle_config_read(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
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
void app_srv_handle_command_exec_write(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_command_exec_resize(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_command_exec_terminate(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_thread_read(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_account_read(app_server_t* srv, const csilk_json_t* id_node);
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

/* app_server_fs.c */
void app_srv_fs_watches_shutdown(app_server_t* srv);
void app_srv_handle_fs_read_file(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_fs_write_file(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_fs_read_directory(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_fs_create_directory(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_fs_create_unique_directory(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_fs_get_metadata(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_fs_remove(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_fs_copy(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_fs_watch(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_fs_unwatch(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);

/* app_server_config.c v2 */
void app_srv_handle_config_value_write(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_config_batch_write(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_config_mcp_reload(app_server_t* srv, const csilk_json_t* id_node);
void app_srv_handle_config_requirements_read(app_server_t* srv, const csilk_json_t* id_node);

/* app_server_thread_ext.c */
void app_srv_handle_thread_attachment_add(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_thread_attachment_list(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_thread_attachment_remove(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_thread_attachment_owner_list(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);

/* app_server_schema_host.c */
void app_srv_schema_append_host_json(const char* v2_dir, csilk_json_t* one_of);
bool app_srv_schema_append_host_ts(FILE* tfp);
void app_srv_handle_thread_section_list(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_thread_section_create(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_thread_section_update(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_thread_section_delete(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_thread_section_move(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_thread_goal_get(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_thread_goal_set(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_thread_goal_clear(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);

/* app_server_extensions.c v2 */
void app_srv_handle_mcp_server_tool_call(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_mcp_server_resource_read(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_mcp_server_status_list(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_mcp_server_oauth_login(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
void app_srv_handle_elicitation_respond(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params);
int  app_srv_mcp_elicitation_cb(const char* server_name, const char* params_json, char* out_resp, size_t out_cap, void* udata);

/* app_server_schema.c */
int app_srv_run_generate_json_schema(int argc, char** argv);
int app_srv_run_generate_ts(int argc, char** argv);

/* app_server_transport.c */
void app_srv_send_server_request(app_server_t* srv, const char* req_id, const char* method, csilk_json_t* params);
int  app_srv_listen_unix(const char* sock_path);
int  app_srv_listen_ws(const char* host_port, int* out_port);
int  app_srv_ws_accept_handshake(int listen_fd);
int  app_srv_ws_send_text(int fd, const char* data, size_t len);
int  app_srv_ws_read_text(int fd, pthread_mutex_t* write_lock, char** out_buf, size_t* out_len);
int  pico_remote_run_exec(const char* remote_url, const char* token_env, const char* model, const char* prompt, bool json_out, const char* output_last_msg);
int  pico_remote_run_repl(const char* remote_url, const char* token_env, const char* model, const char* initial_prompt);

/* app_server_extensions split priv */
extern csilk_json_t* app_srv_build_mcp_servers_array(const char* ws);
extern csilk_json_t* app_subagent_info_json(const coding_subagent_info_t* info);
extern csilk_json_t* app_subagent_defs_json(const char* ws);

#include "cli/app_server/app_server_priv.h"
#include "cli/app_server/app_server_rpc.h"

#include <pthread.h>
#include <string.h>

bool
app_srv_dispatch_request(app_server_t* srv, const csilk_json_t* req)
{
    const csilk_json_t* id_node = csilk_json_get(req, "id");
    const char*         method = csilk_json_get_string(req, "method");
    const csilk_json_t* params = csilk_json_get(req, "params");

    /* Client response to a server-initiated request (e.g. mcpServer/elicitation/request) */
    if ((!method || !method[0]) && id_node &&
        (csilk_json_get(req, "result") != NULL || csilk_json_get(req, "error") != NULL)) {
        const char* rid_str = csilk_json_is_string(id_node) ? csilk_json_string_value(id_node) : NULL;
        if (rid_str && rid_str[0]) {
            pthread_mutex_lock(&srv->state_lock);
            if (srv->elicit_active && strcmp(srv->elicit_req_id, rid_str) == 0) {
                const csilk_json_t* res_node = csilk_json_get(req, "result");
                char* rs = res_node ? csilk_json_serialize(res_node, NULL) : NULL;
                snprintf(srv->elicit_response_json,
                         sizeof(srv->elicit_response_json),
                         "%s",
                         rs ? rs : "{\"action\":\"decline\"}");
                free(rs);
                srv->elicit_resolved = true;
                pthread_cond_broadcast(&srv->approval_cond);
            }
            pthread_mutex_unlock(&srv->state_lock);
        }
        return false;
    }

    if (!method || !method[0]) {
        app_srv_send_error_with_id(srv, id_node, -32600, "missing method");
    } else if (strcmp(method, "initialize") == 0) {
        app_srv_handle_initialize(srv, id_node);
    } else if (strcmp(method, "workspace/set") == 0) {
        app_srv_handle_workspace_set(srv, id_node, params);
    } else if (strcmp(method, "workspace/git_diff") == 0) {
        app_srv_spawn_async_rpc(srv, id_node, NULL, RPC_ASYNC_GIT_DIFF);
    } else if (strcmp(method, "turn/start") == 0) {
        app_srv_handle_turn_start(srv, id_node, params);
    } else if (strcmp(method, "turn/steer") == 0) {
        app_srv_handle_turn_steer(srv, id_node, params);
    } else if (strcmp(method, "turn/cancel") == 0 || strcmp(method, "turn/interrupt") == 0) {
        app_srv_handle_turn_cancel(srv, id_node);
    } else if (strcmp(method, "approval/respond") == 0) {
        app_srv_handle_approval_respond(srv, id_node, params);
    } else if (strcmp(method, "input/respond") == 0) {
        app_srv_handle_input_respond(srv, id_node, params);
    } else if (strcmp(method, "workspace/files") == 0) {
        app_srv_handle_workspace_files(srv, id_node, params);
    } else if (strcmp(method, "session/reset") == 0 || strcmp(method, "thread/start") == 0) {
        app_srv_handle_session_reset(srv, id_node);
    } else if (strcmp(method, "session/list") == 0 || strcmp(method, "thread/list") == 0) {
        app_srv_handle_session_list(srv, id_node);
    } else if (strcmp(method, "session/resume") == 0 || strcmp(method, "thread/resume") == 0) {
        app_srv_handle_session_resume(srv, id_node, params);
    } else if (strcmp(method, "session/fork") == 0 || strcmp(method, "thread/fork") == 0) {
        app_srv_handle_session_fork(srv, id_node, params);
    } else if (strcmp(method, "skills/list") == 0) {
        app_srv_handle_skills_list(srv, id_node);
    } else if (strcmp(method, "prompts/list") == 0) {
        app_srv_handle_prompts_list(srv, id_node);
    } else if (strcmp(method, "session/rename") == 0) {
        app_srv_handle_session_rename(srv, id_node, params);
    } else if (strcmp(method, "session/delete") == 0) {
        app_srv_handle_session_delete(srv, id_node, params);
    } else if (strcmp(method, "exec_policy/list") == 0) {
        app_srv_handle_exec_policy_list(srv, id_node);
    } else if (strcmp(method, "exec_policy/add") == 0) {
        app_srv_handle_exec_policy_add(srv, id_node, params);
    } else if (strcmp(method, "exec_policy/remove") == 0) {
        app_srv_handle_exec_policy_remove(srv, id_node, params);
    } else if (strcmp(method, "mcp/list") == 0) {
        app_srv_handle_mcp_list(srv, id_node);
    } else if (strcmp(method, "config/read") == 0) {
        app_srv_handle_config_read(srv, id_node, params);
    } else if (strcmp(method, "config/update") == 0) {
        app_srv_handle_config_update(srv, id_node, params);
    } else if (strcmp(method, "config/trust") == 0) {
        app_srv_handle_config_trust(srv, id_node, params);
    } else if (strcmp(method, "doctor/run") == 0) {
        app_srv_spawn_async_rpc(srv, id_node, NULL, RPC_ASYNC_DOCTOR_RUN);
    } else if (strcmp(method, "session/search") == 0) {
        app_srv_handle_session_search(srv, id_node, params);
    } else if (strcmp(method, "session/export") == 0) {
        app_srv_handle_session_export(srv, id_node, params);
    } else if (strcmp(method, "mcp/add") == 0) {
        app_srv_handle_mcp_add(srv, id_node, params);
    } else if (strcmp(method, "mcp/remove") == 0) {
        app_srv_handle_mcp_remove(srv, id_node, params);
    } else if (strcmp(method, "session/compact") == 0 || strcmp(method, "thread/compact/start") == 0) {
        app_srv_spawn_async_rpc(srv, id_node, params, RPC_ASYNC_SESSION_COMPACT);
    } else if (strcmp(method, "session/undo") == 0) {
        app_srv_handle_session_undo(srv, id_node);
    } else if (strcmp(method, "session/checkpoints") == 0) {
        app_srv_handle_session_checkpoints(srv, id_node);
    } else if (strcmp(method, "session/rewind") == 0 || strcmp(method, "thread/rollback") == 0) {
        app_srv_handle_session_rewind(srv, id_node, params);
    } else if (strcmp(method, "exec_policy/check") == 0) {
        app_srv_handle_exec_policy_check(srv, id_node, params);
    } else if (strcmp(method, "mcp/toggle") == 0) {
        app_srv_handle_mcp_toggle(srv, id_node, params);
    } else if (strcmp(method, "mcp/test") == 0) {
        app_srv_spawn_async_rpc(srv, id_node, params, RPC_ASYNC_MCP_TEST);
    } else if (strcmp(method, "mcp/resources") == 0) {
        app_srv_spawn_async_rpc(srv, id_node, params, RPC_ASYNC_MCP_RESOURCES);
    } else if (strcmp(method, "mcp/read_resource") == 0) {
        app_srv_spawn_async_rpc(srv, id_node, params, RPC_ASYNC_MCP_READ_RESOURCE);
    } else if (strcmp(method, "features/list") == 0) {
        app_srv_handle_features_list(srv, id_node);
    } else if (strcmp(method, "features/update") == 0) {
        app_srv_handle_features_update(srv, id_node, params);
    } else if (strcmp(method, "hooks/list") == 0) {
        app_srv_handle_hooks_list(srv, id_node);
    } else if (strcmp(method, "sandbox/status") == 0) {
        app_srv_handle_sandbox_status(srv, id_node);
    } else if (strcmp(method, "model/list") == 0) {
        app_srv_handle_model_list(srv, id_node);
    } else if (strcmp(method, "command/exec") == 0) {
        app_srv_spawn_async_rpc(srv, id_node, params, RPC_ASYNC_COMMAND_EXEC);
    } else if (strcmp(method, "command/exec/write") == 0) {
        app_srv_handle_command_exec_write(srv, id_node, params);
    } else if (strcmp(method, "command/exec/resize") == 0) {
        app_srv_handle_command_exec_resize(srv, id_node, params);
    } else if (strcmp(method, "command/exec/terminate") == 0) {
        app_srv_handle_command_exec_terminate(srv, id_node, params);
    } else if (strcmp(method, "thread/read") == 0) {
        app_srv_handle_thread_read(srv, id_node, params);
    } else if (strcmp(method, "thread/name/set") == 0) {
        app_srv_handle_session_rename(srv, id_node, params);
    } else if (strcmp(method, "account/read") == 0) {
        app_srv_handle_account_read(srv, id_node);
    } else if (strcmp(method, "process/list") == 0) {
        app_srv_handle_process_list(srv, id_node);
    } else if (strcmp(method, "process/stop") == 0) {
        app_srv_handle_process_stop(srv, id_node, params);
    } else if (strcmp(method, "subagent/list") == 0) {
        app_srv_handle_subagent_list(srv, id_node);
    } else if (strcmp(method, "subagent/defs") == 0) {
        app_srv_handle_subagent_defs(srv, id_node);
    } else if (strcmp(method, "subagent/get") == 0) {
        app_srv_handle_subagent_get(srv, id_node, params);
    } else if (strcmp(method, "subagent/spawn") == 0) {
        app_srv_spawn_async_rpc(srv, id_node, params, RPC_ASYNC_SUBAGENT_SPAWN);
    } else if (strcmp(method, "subagent/send") == 0) {
        app_srv_spawn_async_rpc(srv, id_node, params, RPC_ASYNC_SUBAGENT_SEND);
    } else if (strcmp(method, "subagent/cancel") == 0) {
        app_srv_handle_subagent_cancel(srv, id_node, params);
    } else if (strcmp(method, "subagent/close") == 0) {
        app_srv_handle_subagent_close(srv, id_node, params);
    } else if (strcmp(method, "subagent/route") == 0) {
        app_srv_handle_subagent_route(srv, id_node, params);
    } else if (strcmp(method, "subagent/auto_mode") == 0) {
        app_srv_handle_subagent_set_auto_mode(srv, id_node, params);
    } else if (strcmp(method, "review/start") == 0) {
        app_srv_handle_review_start(srv, id_node, params);
    } else if (strcmp(method, "worktree/list") == 0) {
        app_srv_handle_worktree_list(srv, id_node);
    } else if (strcmp(method, "worktree/create") == 0) {
        app_srv_handle_worktree_create(srv, id_node, params);
    } else if (strcmp(method, "worktree/diff") == 0) {
        app_srv_handle_worktree_diff(srv, id_node, params);
    } else if (strcmp(method, "worktree/apply") == 0) {
        app_srv_handle_worktree_apply(srv, id_node, params);
    } else if (strcmp(method, "worktree/merge") == 0) {
        app_srv_handle_worktree_merge(srv, id_node, params);
    } else if (strcmp(method, "worktree/remove") == 0) {
        app_srv_handle_worktree_remove(srv, id_node, params);
    } else if (strcmp(method, "worktree/clean") == 0) {
        app_srv_handle_worktree_clean(srv, id_node, params);
    } else if (strcmp(method, "memories/list") == 0) {
        app_srv_handle_memories_list(srv, id_node, params);
    } else if (strcmp(method, "memories/save") == 0) {
        app_srv_handle_memories_save(srv, id_node, params);
    } else if (strcmp(method, "memories/delete") == 0) {
        app_srv_handle_memories_delete(srv, id_node, params);
    } else if (strcmp(method, "memories/clear") == 0) {
        app_srv_handle_memories_clear(srv, id_node, params);
    } else if (strcmp(method, "fs/readFile") == 0) {
        app_srv_handle_fs_read_file(srv, id_node, params);
    } else if (strcmp(method, "fs/writeFile") == 0) {
        app_srv_handle_fs_write_file(srv, id_node, params);
    } else if (strcmp(method, "fs/readDirectory") == 0) {
        app_srv_handle_fs_read_directory(srv, id_node, params);
    } else if (strcmp(method, "fs/createDirectory") == 0) {
        app_srv_handle_fs_create_directory(srv, id_node, params);
    } else if (strcmp(method, "fs/createUniqueDirectory") == 0) {
        app_srv_handle_fs_create_unique_directory(srv, id_node, params);
    } else if (strcmp(method, "fs/getMetadata") == 0) {
        app_srv_handle_fs_get_metadata(srv, id_node, params);
    } else if (strcmp(method, "fs/remove") == 0) {
        app_srv_handle_fs_remove(srv, id_node, params);
    } else if (strcmp(method, "fs/copy") == 0) {
        app_srv_handle_fs_copy(srv, id_node, params);
    } else if (strcmp(method, "fs/watch") == 0) {
        app_srv_handle_fs_watch(srv, id_node, params);
    } else if (strcmp(method, "fs/unwatch") == 0) {
        app_srv_handle_fs_unwatch(srv, id_node, params);
    } else if (strcmp(method, "config/value/write") == 0) {
        app_srv_handle_config_value_write(srv, id_node, params);
    } else if (strcmp(method, "config/batchWrite") == 0) {
        app_srv_handle_config_batch_write(srv, id_node, params);
    } else if (strcmp(method, "config/mcpServer/reload") == 0) {
        app_srv_handle_config_mcp_reload(srv, id_node);
    } else if (strcmp(method, "configRequirements/read") == 0) {
        app_srv_handle_config_requirements_read(srv, id_node);
    } else if (strcmp(method, "thread/attachment/add") == 0) {
        app_srv_handle_thread_attachment_add(srv, id_node, params);
    } else if (strcmp(method, "thread/attachment/list") == 0) {
        app_srv_handle_thread_attachment_list(srv, id_node, params);
    } else if (strcmp(method, "thread/attachment/remove") == 0) {
        app_srv_handle_thread_attachment_remove(srv, id_node, params);
    } else if (strcmp(method, "thread/attachmentOwner/list") == 0) {
        app_srv_handle_thread_attachment_owner_list(srv, id_node, params);
    } else if (strcmp(method, "threadSection/list") == 0) {
        app_srv_handle_thread_section_list(srv, id_node, params);
    } else if (strcmp(method, "threadSection/create") == 0) {
        app_srv_handle_thread_section_create(srv, id_node, params);
    } else if (strcmp(method, "threadSection/update") == 0) {
        app_srv_handle_thread_section_update(srv, id_node, params);
    } else if (strcmp(method, "threadSection/delete") == 0) {
        app_srv_handle_thread_section_delete(srv, id_node, params);
    } else if (strcmp(method, "thread/section/move") == 0) {
        app_srv_handle_thread_section_move(srv, id_node, params);
    } else if (strcmp(method, "thread/goal/get") == 0) {
        app_srv_handle_thread_goal_get(srv, id_node, params);
    } else if (strcmp(method, "thread/goal/set") == 0) {
        app_srv_handle_thread_goal_set(srv, id_node, params);
    } else if (strcmp(method, "thread/goal/clear") == 0) {
        app_srv_handle_thread_goal_clear(srv, id_node, params);
    } else if (strcmp(method, "mcpServer/tool/call") == 0) {
        app_srv_spawn_async_rpc(srv, id_node, params, RPC_ASYNC_MCP_TOOL_CALL);
    } else if (strcmp(method, "mcpServer/resource/read") == 0) {
        app_srv_spawn_async_rpc(srv, id_node, params, RPC_ASYNC_MCP_RESOURCE_READ);
    } else if (strcmp(method, "mcpServerStatus/list") == 0) {
        app_srv_handle_mcp_server_status_list(srv, id_node, params);
    } else if (strcmp(method, "mcpServer/oauth/login") == 0) {
        app_srv_handle_mcp_server_oauth_login(srv, id_node, params);
    } else if (strcmp(method, "elicitation/respond") == 0) {
        app_srv_handle_elicitation_respond(srv, id_node, params);
    } else if (strcmp(method, "shutdown") == 0) {
        pthread_mutex_lock(&srv->state_lock);
        srv->shutdown_requested = true;
        srv->turn_cancel = true;
        pthread_cond_broadcast(&srv->approval_cond);
        pthread_mutex_unlock(&srv->state_lock);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        app_srv_send_result_with_id(srv, id_node, res);
        return true;
    } else {
        app_srv_send_error_with_id(srv, id_node, -32601, "method not found");
    }
    return false;
}

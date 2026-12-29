#include "services/ai/coding/tools/coding_tools_agent_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

csilk_json_t*
coding_tools_agent_priv_info_to_json(const coding_subagent_info_t* info, const char* summary)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "agent_id", info->agent_id);
    csilk_json_add_string(o, "role", info->role);
    if (info->nickname[0]) {
        csilk_json_add_string(o, "nickname", info->nickname);
    }
    csilk_json_add_string(o, "status", coding_subagent_status_to_string(info->status));
    csilk_json_add_string(o, "mode", ai_sandbox_mode_to_string(info->sandbox_mode));
    csilk_json_add_string(o, "task", info->task_preview);
    if (info->model_name[0]) {
        csilk_json_add_string(o, "model", info->model_name);
    }
    if (info->current_tool[0]) {
        csilk_json_add_string(o, "current_tool", info->current_tool);
    }
    csilk_json_add_number(o, "depth", (double)info->depth);
    csilk_json_add_number(o, "turns_completed", (double)info->turns_completed);
    csilk_json_add_number(o, "iterations", (double)info->iterations_done);
    csilk_json_add_number(o, "tool_calls", (double)info->tool_calls_count);
    csilk_json_add_number(o, "prompt_tokens", (double)info->prompt_tokens);
    csilk_json_add_number(o, "completion_tokens", (double)info->completion_tokens);
    csilk_json_add_number(o, "total_tokens", (double)info->total_tokens);
    csilk_json_add_number(o, "cost_usd", info->total_cost);
    if (info->downgraded) {
        csilk_json_add_bool(o, "downgraded", true);
    }
    if (info->worktree_path[0]) {
        csilk_json_add_string(o, "worktree_path", info->worktree_path);
    }
    if (info->worktree_diff_stat[0]) {
        csilk_json_add_string(o, "worktree_diff_stat", info->worktree_diff_stat);
    }
    csilk_json_add_bool(o, "auto_routed_role", info->auto_routed_role);
    if (info->error[0]) {
        csilk_json_add_string(o, "error", info->error);
    }
    if (summary) {
        csilk_json_add_string(o, "summary", summary);
    }
    return o;
}

static char*
exec_subagent_spawn_common(const ai_tool_context_t* ctx,
                           const csilk_json_t*      args,
                           bool                     default_background)
{
    const char* task = csilk_json_get_string(args, "task");
    if (!task || !task[0]) {
        task = csilk_json_get_string(args, "message");
    }
    if (!task || !task[0]) {
        return ai_tool_json_error("task (or message) is required", 0);
    }
    bool background = default_background;
    const csilk_json_t* bg_n = csilk_json_get(args, "background");
    if (bg_n && csilk_json_is_bool(bg_n)) {
        background = csilk_json_bool_value(bg_n);
    }
    bool fork_context = false;
    const csilk_json_t* fc_n = csilk_json_get(args, "fork_context");
    if (fc_n && csilk_json_is_bool(fc_n)) {
        fork_context = csilk_json_bool_value(fc_n);
    }
    int max_turns = (int)db_get_int(args, "max_turns");
    if (max_turns < 0) {
        max_turns = 0;
    }
    if (max_turns > 30) {
        max_turns = 30;
    }

    const char* isolation = csilk_json_get_string(args, "isolation");
    bool        use_worktree = (isolation && strcasecmp(isolation, "worktree") == 0);
    const char* role = csilk_json_get_string(args, "role");
    if (!role || !role[0]) {
        role = csilk_json_get_string(args, "agent_type");
    }
    coding_subagent_spawn_opts_t sopts = {
        .user_id = (int)ctx->user_id,
        .task = task,
        .role = role,
        .nickname = csilk_json_get_string(args, "nickname"),
        .mode = csilk_json_get_string(args, "mode"),
        .workspace_root = ctx->workspace_root,
        .cwd = csilk_json_get_string(args, "cwd"),
        .extra_writable_dirs = (const char* const*)ctx->extra_writable_dirs,
        .extra_writable_dir_count = ctx->extra_writable_dir_count,
        .parent_sandbox = ctx->sandbox_mode,
        .parent_approval = ctx->approval_policy,
        .execution_policy = ctx->execution_policy,
        .parent_agent_id = ctx->subagent_id,
        .parent_depth = ctx->subagent_depth,
        .max_depth_override = ctx->subagent_max_depth,
        .max_turns = max_turns,
        .provider_id = ctx->provider_id,
        .model_name = csilk_json_get_string(args, "model"),
        .parent_model_name = ctx->model_name,
        .reasoning_effort = csilk_json_get_string(args, "reasoning_effort"),
        .tools_override = csilk_json_get_string(args, "tools"),
        .enable_web_search = ctx->enable_web_search,
        .background = background,
        .fork_context = fork_context,
        .use_worktree = use_worktree,
        .parent_messages = fork_context ? ctx->parent_messages : NULL,
        .sync_cancel_token = background ? NULL : ctx->cancel_token,
        .sync_tool_call_id = background ? NULL : ctx->tool_call_id,
        .sync_on_output_chunk = background ? NULL : ctx->on_output_chunk,
        .sync_on_file_diff = background ? NULL : ctx->on_file_diff,
        .sync_cb_udata = background ? NULL : ctx->callback_udata,
    };

    coding_subagent_info_t info;
    memset(&info, 0, sizeof(info));
    char* summary = NULL;
    char  err_buf[256] = {0};
    if (coding_subagent_spawn(&sopts, &info, background ? NULL : &summary, err_buf, sizeof(err_buf)) != 0) {
        free(summary);
        return ai_tool_json_error(err_buf[0] ? err_buf : "failed to spawn subagent", 0);
    }

    csilk_json_t* res = coding_tools_agent_priv_info_to_json(&info, summary ? summary : NULL);
    bool          ok = background || (info.status == CODING_SUBAGENT_COMPLETED);
    csilk_json_add_bool(res, "ok", ok);
    if (info.downgraded) {
        csilk_json_add_string(res,
                              "note",
                              "downgraded to read-only because parent session is not auto-approved workspace-write");
    }
    if (!ok && info.error[0] && !csilk_json_get(res, "error")) {
        csilk_json_add_string(res, "error", info.error);
    }
    free(summary);
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_delegate_task(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    return exec_subagent_spawn_common(ctx, args, false);
}

char*
coding_tool_exec_spawn_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    return exec_subagent_spawn_common(ctx, args, true);
}

static char*
exec_send_common(const ai_tool_context_t* ctx,
                 const csilk_json_t*      args,
                 bool                     default_wait)
{
    const char* agent_id = csilk_json_get_string(args, "agent_id");
    if (!agent_id || !agent_id[0]) {
        agent_id = csilk_json_get_string(args, "id");
    }
    const char* message = csilk_json_get_string(args, "message");
    if (!agent_id || !agent_id[0] || !message || !message[0]) {
        return ai_tool_json_error("agent_id (or id) and message are required", 0);
    }
    bool wait = default_wait;
    const csilk_json_t* w_n = csilk_json_get(args, "wait");
    if (w_n && csilk_json_is_bool(w_n)) {
        wait = csilk_json_bool_value(w_n);
    }
    bool interrupt = false;
    const csilk_json_t* int_n = csilk_json_get(args, "interrupt");
    if (int_n && csilk_json_is_bool(int_n)) {
        interrupt = csilk_json_bool_value(int_n);
    }
    int timeout_ms = (int)db_get_int(args, "timeout_ms");
    if (timeout_ms <= 0) {
        timeout_ms = 120000;
    }

    coding_subagent_info_t info;
    memset(&info, 0, sizeof(info));
    char* summary = NULL;
    bool  steered = false;
    char  err_buf[256] = {0};
    if (coding_subagent_send_ex(agent_id,
                                message,
                                interrupt,
                                wait,
                                timeout_ms,
                                &info,
                                wait ? &summary : NULL,
                                &steered,
                                ctx ? ctx->cancel_token : NULL,
                                err_buf,
                                sizeof(err_buf)) != 0) {
        free(summary);
        return ai_tool_json_error(err_buf[0] ? err_buf : "send_to_agent failed", 0);
    }
    csilk_json_t* res = coding_tools_agent_priv_info_to_json(&info, summary ? summary : NULL);
    bool          ok = (!wait) || steered || (info.status == CODING_SUBAGENT_COMPLETED);
    csilk_json_add_bool(res, "ok", ok);
    csilk_json_add_bool(res, "steered", steered);
    csilk_json_add_bool(res, "interrupted", interrupt);
    free(summary);
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_send_to_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    return exec_send_common(ctx, args, true);
}

char*
coding_tool_exec_send_input(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    return exec_send_common(ctx, args, false);
}

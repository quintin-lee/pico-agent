#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_outline.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/schema.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t s_plan_cb_lock = PTHREAD_MUTEX_INITIALIZER;

/* -------------------------------------------------------------------------- */
/* Tool 7: update_plan                                                        */
/* -------------------------------------------------------------------------- */

static bool
is_valid_plan_status(const char* s)
{
    return s && (strcmp(s, "pending") == 0 || strcmp(s, "in_progress") == 0 ||
                 strcmp(s, "completed") == 0);
}

char*
coding_tool_exec_update_plan(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const csilk_json_t* plan_arr = csilk_json_get_array(args, "plan");
    if (!plan_arr || !csilk_json_is_array(plan_arr)) {
        return ai_tool_json_error("plan must be an array of {step, status}", 0);
    }
    const char*   explanation = csilk_json_get_string(args, "explanation");
    size_t        n = csilk_json_array_size(plan_arr);
    int           completed = 0;
    int           in_progress = 0;
    int           pending = 0;
    csilk_json_t* norm_plan = csilk_json_array();

    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* item = csilk_json_array_get(plan_arr, i);
        if (!item || !csilk_json_is_object(item)) {
            csilk_json_free(norm_plan);
            return ai_tool_json_error("each plan item must be an object with step and status", 0);
        }
        const char* step = csilk_json_get_string(item, "step");
        const char* status = csilk_json_get_string(item, "status");
        if (!step || !step[0]) {
            csilk_json_free(norm_plan);
            return ai_tool_json_error("plan item step must be a non-empty string", 0);
        }
        if (!is_valid_plan_status(status)) {
            csilk_json_free(norm_plan);
            return ai_tool_json_error(
                "plan item status must be pending, in_progress, or completed", 0);
        }
        if (strcmp(status, "completed") == 0) {
            completed++;
        } else if (strcmp(status, "in_progress") == 0) {
            in_progress++;
        } else {
            pending++;
        }
        csilk_json_t* ni = csilk_json_object();
        csilk_json_add_string(ni, "step", step);
        csilk_json_add_string(ni, "status", status);
        csilk_json_array_append(norm_plan, ni);
    }

    csilk_json_t* payload = csilk_json_object();
    if (explanation && explanation[0]) {
        csilk_json_add_string(payload, "explanation", explanation);
    }
    csilk_json_add_array(payload, "plan", norm_plan);
    size_t plen = 0;
    char*  pjson = csilk_json_serialize(payload, &plen);
    csilk_json_free(payload);

    if (ctx && ctx->on_plan_update && pjson) {
        pthread_mutex_lock(&s_plan_cb_lock);
        ctx->on_plan_update(ctx->tool_call_id, pjson, ctx->callback_udata);
        pthread_mutex_unlock(&s_plan_cb_lock);
    }
    free(pjson);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_number(res, "steps", (double)n);
    csilk_json_add_number(res, "completed", (double)completed);
    csilk_json_add_number(res, "in_progress", (double)in_progress);
    csilk_json_add_number(res, "pending", (double)pending);
    return ai_tool_json_serialize_free(res);
}


/* -------------------------------------------------------------------------- */
/* Tool 11: view_image                                                        */
/* -------------------------------------------------------------------------- */

char*
coding_tool_exec_view_image(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* rel_path = csilk_json_get_string(args, "path");
    const char* prompt = csilk_json_get_string(args, "prompt");
    if (!rel_path || !rel_path[0]) {
        return ai_tool_json_error("path is required", 0);
    }
    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               rel_path,
                               false,
                               allow_outside,
                               false,
                               resolved,
                               sizeof(resolved),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid image path", 0);
    }
    const char* paths[1] = {resolved};
    char*       analysis = NULL;
    if (coding_image_analyze_files(paths,
                                   1,
                                   prompt,
                                   ctx->provider_id,
                                   ctx->model_name,
                                   &analysis,
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
        free(analysis);
        return ai_tool_json_error(err_buf[0] ? err_buf : "image analysis failed", 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "path", make_relative_display(ctx->workspace_root, resolved));
    csilk_json_add_string(res, "analysis", analysis ? analysis : "");
    free(analysis);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 12: delegate_task & async multi-agent subagent toolset                */
/* -------------------------------------------------------------------------- */

static csilk_json_t*
subagent_info_to_json(const coding_subagent_info_t* info, const char* summary)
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

    csilk_json_t* res = subagent_info_to_json(&info, summary ? summary : NULL);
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
    csilk_json_t* res = subagent_info_to_json(&info, summary ? summary : NULL);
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

char*
coding_tool_exec_wait_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* id_ptrs[CODING_SUBAGENT_MAX_SLOTS];
    size_t      id_cnt = 0;

    const char* single_id = csilk_json_get_string(args, "agent_id");
    if (!single_id || !single_id[0]) {
        single_id = csilk_json_get_string(args, "id");
    }
    if (single_id && single_id[0]) {
        id_ptrs[id_cnt++] = single_id;
    }
    const csilk_json_t* arr = csilk_json_get_array(args, "agent_ids");
    if (!arr || !csilk_json_is_array(arr)) {
        arr = csilk_json_get_array(args, "ids");
    }
    if (arr && csilk_json_is_array(arr)) {
        size_t n = csilk_json_array_size(arr);
        for (size_t i = 0; i < n && id_cnt < CODING_SUBAGENT_MAX_SLOTS; i++) {
            const char* s = csilk_json_string_value(csilk_json_array_get(arr, i));
            if (s && s[0]) {
                id_ptrs[id_cnt++] = s;
            }
        }
    }

    bool wait_all = true;
    const csilk_json_t* wa_n = csilk_json_get(args, "wait_all");
    if (wa_n && csilk_json_is_bool(wa_n)) {
        wait_all = csilk_json_bool_value(wa_n);
    }
    int timeout_ms = (int)db_get_int(args, "timeout_ms");
    if (timeout_ms <= 0) {
        timeout_ms = 120000;
    }

    coding_subagent_info_t infos[CODING_SUBAGENT_MAX_SLOTS];
    char*                  summaries[CODING_SUBAGENT_MAX_SLOTS];
    memset(summaries, 0, sizeof(summaries));
    size_t out_cnt = 0;
    bool   timed_out = false;
    char   err_buf[256] = {0};

    if (coding_subagent_wait_cancel(id_cnt > 0 ? id_ptrs : NULL,
                                    id_cnt,
                                    wait_all,
                                    timeout_ms,
                                    infos,
                                    summaries,
                                    CODING_SUBAGENT_MAX_SLOTS,
                                    &out_cnt,
                                    &timed_out,
                                    ctx ? ctx->cancel_token : NULL,
                                    err_buf,
                                    sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "wait_agent failed", 0);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "timed_out", timed_out);
    csilk_json_t* agents = csilk_json_array();
    for (size_t i = 0; i < out_cnt; i++) {
        csilk_json_array_append(agents, subagent_info_to_json(&infos[i], summaries[i]));
        free(summaries[i]);
    }
    csilk_json_add_array(res, "agents", agents);
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_list_agents(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    bool include_defs = args ? (csilk_json_get_bool(args, "include_defs") != 0) : false;

    coding_subagent_info_t infos[CODING_SUBAGENT_MAX_SLOTS];
    size_t                 n = coding_subagent_list(infos, CODING_SUBAGENT_MAX_SLOTS);
    int                    max_c = 0, max_d = 0, def_t = 0;
    coding_subagent_get_limits(&max_c, &max_d, &def_t);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_t* agents = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        csilk_json_array_append(agents, subagent_info_to_json(&infos[i], NULL));
    }
    csilk_json_add_array(res, "agents", agents);

    const char* auto_mode_str =
        coding_subagent_auto_mode_to_string(coding_subagent_get_auto_mode());
    csilk_json_t* lim = csilk_json_object();
    csilk_json_add_number(lim, "max_concurrent", (double)max_c);
    csilk_json_add_number(lim, "max_depth", (double)max_d);
    csilk_json_add_number(lim, "default_max_turns", (double)def_t);
    csilk_json_add_string(lim, "auto_mode", auto_mode_str);
    csilk_json_add_object(res, "limits", lim);
    csilk_json_add_string(res, "auto_mode", auto_mode_str);

    if (include_defs) {
        coding_subagent_def_t defs[32];
        size_t                dn = coding_subagent_discover_defs(ctx->workspace_root, defs, 32);
        csilk_json_t*         darr = csilk_json_array();
        for (size_t i = 0; i < dn; i++) {
            csilk_json_t* d = csilk_json_object();
            csilk_json_add_string(d, "name", defs[i].name);
            csilk_json_add_string(d, "source", defs[i].source);
            csilk_json_add_string(d, "mode", ai_sandbox_mode_to_string(defs[i].mode));
            csilk_json_add_string(d, "description", defs[i].description);
            if (defs[i].when_to_use[0]) {
                csilk_json_add_string(d, "when_to_use", defs[i].when_to_use);
            }
            if (defs[i].triggers[0]) {
                csilk_json_add_string(d, "triggers", defs[i].triggers);
            }
            csilk_json_add_bool(d, "auto_invoke", defs[i].auto_invoke);
            if (defs[i].tools[0]) {
                csilk_json_add_string(d, "tools", defs[i].tools);
            }
            csilk_json_add_number(d, "max_turns", (double)defs[i].max_turns);
            csilk_json_array_append(darr, d);
        }
        csilk_json_add_array(res, "defs", darr);
    }
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_close_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    (void)ctx;
    const char* agent_id = csilk_json_get_string(args, "agent_id");
    if (!agent_id || !agent_id[0]) {
        agent_id = csilk_json_get_string(args, "id");
    }
    if (!agent_id || !agent_id[0]) {
        return ai_tool_json_error("agent_id is required (id or 'all')", 0);
    }
    bool cancel_only = args ? (csilk_json_get_bool(args, "cancel_only") != 0) : false;
    char err_buf[256] = {0};
    int  rc = cancel_only ? coding_subagent_cancel(agent_id, err_buf, sizeof(err_buf))
                          : coding_subagent_close(agent_id, err_buf, sizeof(err_buf));
    if (rc != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "close_agent failed", 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "agent_id", agent_id);
    csilk_json_add_string(res, "action", cancel_only ? "cancelled" : "closed");
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_resume_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* agent_id = csilk_json_get_string(args, "id");
    if (!agent_id || !agent_id[0]) {
        agent_id = csilk_json_get_string(args, "agent_id");
    }
    if (!agent_id || !agent_id[0]) {
        return ai_tool_json_error("id (or agent_id) is required", 0);
    }
    coding_subagent_info_t info;
    memset(&info, 0, sizeof(info));
    char err_buf[256] = {0};
    if (coding_subagent_resume(agent_id, &info, err_buf, sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "resume_agent failed", 0);
    }
    const char* message = csilk_json_get_string(args, "message");
    if (message && message[0]) {
        bool wait = true;
        const csilk_json_t* w_n = csilk_json_get(args, "wait");
        if (w_n && csilk_json_is_bool(w_n)) {
            wait = csilk_json_bool_value(w_n);
        }
        int timeout_ms = (int)db_get_int(args, "timeout_ms");
        if (timeout_ms <= 0) {
            timeout_ms = 120000;
        }
        char* summary = NULL;
        bool  steered = false;
        if (coding_subagent_send_ex(agent_id,
                                    message,
                                    false,
                                    wait,
                                    timeout_ms,
                                    &info,
                                    wait ? &summary : NULL,
                                    &steered,
                                    ctx ? ctx->cancel_token : NULL,
                                    err_buf,
                                    sizeof(err_buf)) != 0) {
            free(summary);
            return ai_tool_json_error(err_buf[0] ? err_buf : "resume_agent follow-up failed", 0);
        }
        csilk_json_t* res = subagent_info_to_json(&info, summary ? summary : NULL);
        csilk_json_add_bool(res, "ok", (!wait) || (info.status == CODING_SUBAGENT_COMPLETED));
        csilk_json_add_bool(res, "resumed", true);
        free(summary);
        return ai_tool_json_serialize_free(res);
    }
    csilk_json_t* res = subagent_info_to_json(&info, NULL);
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "resumed", true);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 13: request_user_input                                                */
/* -------------------------------------------------------------------------- */

char*
coding_tool_exec_request_user_input(const ai_tool_t*         tool,
                        const ai_tool_context_t* ctx,
                        const csilk_json_t*      args)
{
    (void)tool;
    const csilk_json_t* questions = args ? csilk_json_get_array(args, "questions") : NULL;
    if (!questions || !csilk_json_is_array(questions) || csilk_json_array_size(questions) == 0) {
        return ai_tool_json_error("questions array (1..3 items) is required", 0);
    }
    size_t n = csilk_json_array_size(questions);
    if (n > 3) {
        return ai_tool_json_error("at most 3 questions are allowed per request_user_input call", 0);
    }

    csilk_json_t* norm_q = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* q = csilk_json_array_get(questions, i);
        if (!q || !csilk_json_is_object(q)) {
            csilk_json_free(norm_q);
            return ai_tool_json_error("each question must be an object", 0);
        }
        const char* qtext = csilk_json_get_string(q, "question");
        if (!qtext || !qtext[0]) {
            csilk_json_free(norm_q);
            return ai_tool_json_error("each question requires a non-empty 'question' field", 0);
        }
        const char* qid = csilk_json_get_string(q, "id");
        char        auto_id[16];
        if (!qid || !qid[0]) {
            snprintf(auto_id, sizeof(auto_id), "q%zu", i + 1);
            qid = auto_id;
        }
        const char* header = csilk_json_get_string(q, "header");
        csilk_json_t* nq = csilk_json_object();
        csilk_json_add_string(nq, "id", qid);
        csilk_json_add_string(nq, "header", (header && header[0]) ? header : qid);
        csilk_json_add_string(nq, "question", qtext);
        const csilk_json_t* opts = csilk_json_get_array(q, "options");
        if (opts && csilk_json_is_array(opts)) {
            csilk_json_t* nopts = csilk_json_array();
            size_t on = csilk_json_array_size(opts);
            for (size_t oi = 0; oi < on && oi < 6; oi++) {
                const csilk_json_t* o = csilk_json_array_get(opts, oi);
                if (!o || !csilk_json_is_object(o)) {
                    continue;
                }
                const char* label = csilk_json_get_string(o, "label");
                if (!label || !label[0]) {
                    continue;
                }
                const char* desc = csilk_json_get_string(o, "description");
                csilk_json_t* no = csilk_json_object();
                csilk_json_add_string(no, "label", label);
                csilk_json_add_string(no, "description", desc ? desc : "");
                csilk_json_array_append(nopts, no);
            }
            csilk_json_add_array(nq, "options", nopts);
        }
        csilk_json_array_append(norm_q, nq);
    }

    if (!ctx || ctx->subagent_depth > 0 || !ctx->on_user_input_request) {
        csilk_json_free(norm_q);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", false);
        csilk_json_add_bool(res, "non_interactive", true);
        csilk_json_add_string(
            res,
            "error",
            "request_user_input is unavailable in non-interactive mode; proceed with a sensible default");
        return ai_tool_json_serialize_free(res);
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_array(payload, "questions", norm_q);
    size_t qlen = 0;
    char*  qjson = csilk_json_serialize(payload, &qlen);
    csilk_json_free(payload);
    if (!qjson) {
        return ai_tool_json_error("out of memory serializing questions", 0);
    }

    char* elicit_content = NULL;
    coding_hook_elicit_action_t eact = coding_hooks_run_elicitation(
        ctx->workspace_root, "request_user_input", "Interactive user input requested", qjson, &elicit_content);
    if (eact == CODING_HOOK_ELICIT_DECLINE || eact == CODING_HOOK_ELICIT_CANCEL) {
        free(elicit_content);
        free(qjson);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", false);
        csilk_json_add_bool(res, "cancelled", true);
        csilk_json_add_string(res, "error", "elicitation declined by hook");
        return ai_tool_json_serialize_free(res);
    }
    if (eact == CODING_HOOK_ELICIT_ACCEPT && elicit_content && elicit_content[0]) {
        free(qjson);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        csilk_json_t* parsed = csilk_json_parse(elicit_content);
        if (parsed) {
            csilk_json_add_object(res, "answers", parsed);
        } else {
            csilk_json_add_string(res, "answers", elicit_content);
        }
        free(elicit_content);
        return ai_tool_json_serialize_free(res);
    }
    free(elicit_content);

    coding_hooks_run_notification(
        ctx->workspace_root, "", "elicitation_dialog", "request_user_input", "Waiting for user input");

    char ans_buf[4096] = {0};
    int  rc = ctx->on_user_input_request(
        ctx->tool_call_id, qjson, ans_buf, sizeof(ans_buf), ctx->callback_udata);
    free(qjson);

    if (rc != 0) {
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", false);
        csilk_json_add_bool(res, "cancelled", true);
        csilk_json_add_string(res, "error", "user cancelled input");
        return ai_tool_json_serialize_free(res);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_t* parsed = csilk_json_parse(ans_buf);
    if (parsed) {
        csilk_json_add_object(res, "answers", parsed);
    } else {
        csilk_json_add_string(res, "answers", ans_buf);
    }
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 14-15: list_mcp_resources / read_mcp_resource                         */
/* -------------------------------------------------------------------------- */

char*
coding_tool_exec_list_mcp_resources(const ai_tool_t*         tool,
                        const ai_tool_context_t* ctx,
                        const csilk_json_t*      args)
{
    (void)tool;
    const char* server = args ? csilk_json_get_string(args, "server") : NULL;
    char        err_buf[256] = {0};
    char*       res = coding_local_mcp_list_resources(
        ctx ? ctx->workspace_root : NULL, server, err_buf, sizeof(err_buf));
    if (!res) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "failed to list MCP resources", 0);
    }
    return res;
}

char*
coding_tool_exec_list_mcp_resource_templates(const ai_tool_t*         tool,
                                             const ai_tool_context_t* ctx,
                                             const csilk_json_t*      args)
{
    (void)tool;
    const char* server = args ? csilk_json_get_string(args, "server") : NULL;
    char        err_buf[256] = {0};
    char*       res = coding_local_mcp_list_resource_templates(
        ctx ? ctx->workspace_root : NULL, server, err_buf, sizeof(err_buf));
    if (!res) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "failed to list MCP resource templates", 0);
    }
    return res;
}

char*
coding_tool_exec_read_mcp_resource(const ai_tool_t*         tool,
                       const ai_tool_context_t* ctx,
                       const csilk_json_t*      args)
{
    (void)tool;
    const char* server = args ? csilk_json_get_string(args, "server") : NULL;
    const char* uri = args ? csilk_json_get_string(args, "uri") : NULL;
    if (!server || !server[0] || !uri || !uri[0]) {
        return ai_tool_json_error("server and uri are required", 0);
    }
    char  err_buf[256] = {0};
    char* res = coding_local_mcp_read_resource(
        ctx ? ctx->workspace_root : NULL, server, uri, err_buf, sizeof(err_buf));
    if (!res) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "failed to read MCP resource", 0);
    }
    return res;
}

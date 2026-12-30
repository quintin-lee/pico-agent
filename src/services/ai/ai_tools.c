#include "services/ai/ai_tools.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/context.h"
#include "services/ai/tools/report_tool.h"
#include "services/ai/coding/context/coding_execution_policy.h"
#include <stdlib.h>
#include <stdio.h>

const csilk_ai_tool_t*
ai_tools_get_definitions(size_t* count)
{
    return ai_tool_get_csilk_definitions(count);
}

char*
ai_tools_execute_parsed(csilk_db_pool_t* pool,
                        int64_t          user_id,
                        int64_t          session_id,
                        csilk_json_t*    args,
                        const char*      name)
{
    ai_tool_context_t* ctx = ai_tool_context_create(pool, user_id, session_id, NULL);
    char*              result = ai_tool_dispatch_parsed(ctx, name, args);
    ai_tool_context_free(ctx);
    return result;
}

/* Token-aware variant: wire the runtime's cooperative cancellation flag into the tool context,
   so the MCP bridge can check cancel before spawn and avoid making remote calls after user cancellation. */
char*
ai_tools_execute_parsed_cancel(csilk_db_pool_t*     pool,
                               int64_t              user_id,
                               int64_t              session_id,
                               csilk_json_t*        args,
                               const char*          name,
                               const volatile bool* cancel_token,
                               const csilk_json_t*  metadata)
{
    return ai_tools_execute_with_coding(
        pool, user_id, session_id, args, name, cancel_token, metadata, NULL);
}

char*
ai_tools_execute_with_coding(csilk_db_pool_t*                  pool,
                             int64_t                           user_id,
                             int64_t                           session_id,
                             csilk_json_t*                     args,
                             const char*                       name,
                             const volatile bool*              cancel_token,
                             const csilk_json_t*               metadata,
                             const ai_tool_coding_exec_opts_t* coding_opts)
{
    /* Parallel-tool worker threads pass pool=NULL (design §5: each thread
     * uses its own db_get_pool() for its own DB operations). Guard against
     * NULL here so the context is created with a safe pool pointer. */
    csilk_db_pool_t*   safe_pool = pool;
    ai_tool_context_t* ctx = ai_tool_context_create(safe_pool, user_id, session_id, NULL);
    if (ctx) {
        ctx->cancel_token = cancel_token;
        ctx->forbid_internal = true;
        if (metadata) {
            if (ctx->metadata) {
                csilk_json_free(ctx->metadata);
            }
            ctx->metadata = csilk_json_copy(metadata);
        }
        if (coding_opts) {
            if (coding_opts->workspace_root && coding_opts->workspace_root[0]) {
                snprintf(ctx->workspace_root,
                         sizeof(ctx->workspace_root),
                         "%s",
                         coding_opts->workspace_root);
            }
            if (coding_opts->extra_writable_dirs && coding_opts->extra_writable_dir_count > 0) {
                size_t copied = 0;
                for (size_t i = 0;
                     i < coding_opts->extra_writable_dir_count &&
                     copied < AI_MAX_EXTRA_WRITABLE_DIRS;
                     i++) {
                    if (coding_opts->extra_writable_dirs[i] &&
                        coding_opts->extra_writable_dirs[i][0]) {
                        char* dup = strdup(coding_opts->extra_writable_dirs[i]);
                        if (dup) {
                            ctx->extra_writable_dirs[copied++] = dup;
                        }
                    }
                }
                ctx->extra_writable_dir_count = copied;
            }
            ctx->sandbox_mode = coding_opts->sandbox_mode;
            ctx->approval_policy = coding_opts->approval_policy;
            ctx->execution_policy = coding_opts->execution_policy;
            if (coding_opts->tool_call_id && coding_opts->tool_call_id[0]) {
                snprintf(
                    ctx->tool_call_id, sizeof(ctx->tool_call_id), "%s", coding_opts->tool_call_id);
            }
            if (coding_opts->task_session_id && coding_opts->task_session_id[0]) {
                snprintf(ctx->task_session_id,
                         sizeof(ctx->task_session_id),
                         "%s",
                         coding_opts->task_session_id);
            }
            if (coding_opts->runner_id && coding_opts->runner_id[0]) {
                snprintf(ctx->runner_id, sizeof(ctx->runner_id), "%s", coding_opts->runner_id);
            }
            if (coding_opts->provider_id && coding_opts->provider_id[0]) {
                snprintf(ctx->provider_id, sizeof(ctx->provider_id), "%s", coding_opts->provider_id);
            }
            if (coding_opts->model_name && coding_opts->model_name[0]) {
                snprintf(ctx->model_name, sizeof(ctx->model_name), "%s", coding_opts->model_name);
            }
            ctx->enable_web_search = coding_opts->enable_web_search;
            ctx->subagent_depth = coding_opts->subagent_depth;
            ctx->subagent_max_depth = coding_opts->subagent_max_depth;
            if (coding_opts->subagent_id && coding_opts->subagent_id[0]) {
                snprintf(ctx->subagent_id, sizeof(ctx->subagent_id), "%s", coding_opts->subagent_id);
            }
            ctx->parent_messages = coding_opts->parent_messages;
            ctx->on_output_chunk = coding_opts->on_output_chunk;
            ctx->on_file_diff = coding_opts->on_file_diff;
            ctx->on_plan_update = coding_opts->on_plan_update;
            ctx->on_user_input_request = coding_opts->on_user_input_request;
            ctx->callback_udata = coding_opts->callback_udata;
        }
    }
    char* result = NULL;
    char  exec_reason[256] = {0};
    if (ctx && coding_exec_policy_tool_blocked(coding_opts ? coding_opts->execution_policy : 0,
                                               name,
                                               args,
                                               exec_reason,
                                               sizeof(exec_reason))) {
        result = coding_exec_policy_blocked_json(exec_reason);
    } else if (ctx) {
        result = ai_tool_dispatch_parsed(ctx, name, args);
    }
    ai_tool_context_free(ctx);
    return result;
}

char*
ai_tools_execute(csilk_db_pool_t* pool,
                 int64_t          user_id,
                 int64_t          session_id,
                 const char*      name,
                 const char*      arguments)
{
    ai_tool_context_t* ctx = ai_tool_context_create(pool, user_id, session_id, NULL);
    char*              result = ai_tool_dispatch(ctx, name, arguments ? arguments : "{}");
    ai_tool_context_free(ctx);
    return result;
}

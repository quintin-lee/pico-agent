#include "services/ai/tools/context.h"
#include "services/ai/policy/permission.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

ai_tool_context_t*
ai_tool_context_create(csilk_db_pool_t* pool,
                       int64_t          user_id,
                       int64_t          session_id,
                       const char*      trace_id)
{
    ai_tool_context_t* ctx = (ai_tool_context_t*)calloc(1, sizeof(ai_tool_context_t));
    if (!ctx) {
        return NULL;
    }
    ctx->pool = pool;
    ctx->user_id = user_id;
    ctx->session_id = session_id;
    if (trace_id && trace_id[0]) {
        strncpy(ctx->trace_id, trace_id, sizeof(ctx->trace_id) - 1);
    } else {
        snprintf(ctx->trace_id,
                 sizeof(ctx->trace_id),
                 "trc_%ld_%lld",
                 (long)time(NULL),
                 (long long)user_id);
    }
    ai_user_role_t role = ai_permission_get_user_role(user_id);
    uint32_t       perm_bits = 0;
    if (ai_permission_role_allows(role, AI_PERM_READ)) {
        perm_bits |= (1u << AI_PERM_READ);
    }
    if (ai_permission_role_allows(role, AI_PERM_WRITE)) {
        perm_bits |= (1u << AI_PERM_WRITE);
    }
    if (ai_permission_role_allows(role, AI_PERM_SENSITIVE)) {
        perm_bits |= (1u << AI_PERM_SENSITIVE);
    }
    ctx->permissions = perm_bits;
    strncpy(ctx->locale, "zh-CN", sizeof(ctx->locale) - 1);
    strncpy(ctx->timezone, "Asia/Shanghai", sizeof(ctx->timezone) - 1);
    ctx->metadata = csilk_json_object();
    ctx->sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;
    ctx->approval_policy = AI_APPROVAL_ON_REQUEST;
    return ctx;
}

void
ai_tool_context_free(ai_tool_context_t* ctx)
{
    if (!ctx) {
        return;
    }
    if (ctx->metadata) {
        csilk_json_free(ctx->metadata);
    }
    for (size_t i = 0; i < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        free(ctx->extra_writable_dirs[i]);
        ctx->extra_writable_dirs[i] = NULL;
    }
    free(ctx);
}

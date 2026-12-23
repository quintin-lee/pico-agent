/**
 * @file mcp_bridge.c
 * @brief MCP 远端工具桥接层实现 — M2
 *
 * 三条入口：
 *  1. mcp_bridge_merge_tools：内置工具 + 当前用户已启用 MCP 缓存工具合并为
 *     一个堆分配 csilk_ai_tool_t* 数组（loop.c step4 喂 LLM）。
 *  2. mcp_bridge_dispatch：dispatcher 对 "mcp__<id>__<tool>"（兼容旧 "mcp:<id>:<tool>"）前缀路由目标，
 *     完整 R-MCP 策略 + 远端调用 + 审计。
 *  3. mcp_bridge_refresh_server：controller /test + /refresh 实装，
 *     initialize + tools/list 回写缓存 + discovered_at。
 */

#include "services/ai/tools/mcp/mcp_bridge.h"

#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/mcp/mcp_client.h"
#include "services/ai/tools/mcp/mcp_config.h"
#include "services/ai/tools/mcp/mcp_stdio_pool.h"
#include "services/ai/tools/registry.h"
#include "services/ai/policy/policy.h"
#include "services/ai/policy/risk.h"
#include "services/ai/policy/permission.h"
#include "services/ai/policy/audit.h"
#include "services/ai/policy/rate_limit.h"
#include "domain/auth/repository.h"
#include "common/db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

/* 单个远端工具 description 最大长度（与 entity description[512] 对齐，截断 511） */
#define MF_MCP_TOOL_DESC_MAX 512

/* 远端 input_schema 最大长度（与 entity input_schema[16384] 对齐） */
#define MF_MCP_TOOL_SCHEMA_MAX 16384

/* ================================================================== */
/* MCP 专属限频（设计 §5 rate_limited / §9 PICO_AGENT_MCP_RATE_PER_MIN）
 * 独立于 ai_policy 的全局 60/分 LRU，按 user_id 维度 + 独立上限。
 * 复用共享组件 ai_rate_limit_t（services/ai/policy/rate_limit.h），
 * 两者职责边界见该头文件注释，勿合并为同一实例。 */
ai_rate_limit_t* s_mcp_rate_limit = NULL;
pthread_mutex_t  s_mcp_rate_lock = PTHREAD_MUTEX_INITIALIZER;

#include "mcp_bridge_internal.h"

const csilk_ai_tool_t*
mcp_bridge_merge_tools(csilk_db_pool_t* pool, int64_t user_id, size_t* out_count)
{
    if (!out_count) {
        return NULL;
    }
    *out_count = 0;

    /* 1) 内置工具静态数组（不计入合并堆，但需拷入 merged 数组供统一释放） */
    size_t                 builtin_count = 0;
    const csilk_ai_tool_t* builtin = ai_tool_get_csilk_definitions(&builtin_count);
    size_t                 off = 0; /* 已填充条目数；oom 回滚边界 */

    /* 2) 加载当前用户已启用 MCP 服务器的工具缓存（JOIN mcp_server enabled=1），
       并按缓存 TTL 过滤过期工具（设计 §9 PICO_AGENT_MCP_CACHE_TTL）。 */
    mf_mcp_server_tool_t* cached = NULL;
    size_t                cached_count = 0;
    if (pool && user_id > 0) {
        int rc = mf_mcp_server_tool_repo_load_for_user(pool, user_id, &cached, &cached_count);
        if (rc != 0) {
            cached = NULL;
            cached_count = 0;
        }
    }

    /* 2b) TTL 过滤：构建非过期条目子集（紧凑复制进 kept），原 cached 释放 */
    int ttl = mf_mcp_config_cache_ttl_sec();
    if (cached && cached_count > 0 && ttl > 0) {
        mf_mcp_server_tool_t* kept =
            (mf_mcp_server_tool_t*)calloc(cached_count, sizeof(mf_mcp_server_tool_t));
        size_t kept_count = 0;
        if (kept) {
            for (size_t i = 0; i < cached_count; i++) {
                if (!mcp_tool_is_stale(&cached[i], ttl)) {
                    kept[kept_count++] = cached[i];
                }
            }
            free(cached); /* 释放原列表，kept 接管非过期条目 */
            cached = kept;
            cached_count = kept_count;
        }
    }

    size_t total = builtin_count + cached_count;
    if (total == 0) {
        if (cached) {
            mf_mcp_server_tool_repo_free_list(cached, cached_count);
        }
        *out_count = 0;
        return NULL;
    }

    csilk_ai_tool_t* merged = (csilk_ai_tool_t*)calloc(total, sizeof(csilk_ai_tool_t));
    if (!merged) {
        if (cached) {
            mf_mcp_server_tool_repo_free_list(cached, cached_count);
        }
        *out_count = 0;
        return NULL;
    }

    /* 3a) 深度拷贝内置条目（name/description 堆串，parameters_json 深拷贝 schema），
     *     使 merged 数组所有条目内指针统一为堆分配，free_merged 可安全统一释放 */
    for (size_t i = 0; i < builtin_count; i++) {
        char* bname =
            (char*)calloc(1, strlen(builtin[i].function.name ? builtin[i].function.name : "") + 1);
        char* bdesc = (char*)calloc(
            1, strlen(builtin[i].function.description ? builtin[i].function.description : "") + 1);
        if (!bname || !bdesc) {
            free(bname);
            free(bdesc);
            goto oom;
        }
        if (bname) {
            strcpy(bname, builtin[i].function.name ? builtin[i].function.name : "");
        }
        if (bdesc) {
            strcpy(bdesc, builtin[i].function.description ? builtin[i].function.description : "");
        }
        /* csilk_json_copy 对 immutable JSON (u.ival 非 NULL, u.raw 为 NULL)
           因 !v->u.raw 检查而返回 NULL，导致 LLM 收不到 schema。
           改为 serialize→parse 深拷贝，确保 parameters_json 始终可用。 */
        csilk_json_t* bparams = NULL;
        if (builtin[i].function.parameters_json) {
            size_t blen = 0;
            char*  bstr =
                csilk_json_serialize((csilk_json_t*)builtin[i].function.parameters_json, &blen);
            if (bstr) {
                bparams = csilk_json_parse(bstr);
                free(bstr);
            }
            if (!bparams) {
                bparams = csilk_json_object(); /* 序列化/解析失败退化为空 schema */
            }
        }
        merged[off] = (csilk_ai_tool_t){
            .type = "function",
            .function =
                {
                           .name = bname,
                           .description = bdesc,
                           .parameters_json = bparams,
                           },
        };
        off++;
    }

    /* 3b) 追加 MCP 远端工具（name/description/parameters_json 均堆分配） */
    for (size_t i = 0; i < cached_count; i++) {
        const mf_mcp_server_tool_t* t = &cached[i];

        /* name 统一格式化为 LLM API 安全的 "mcp__<id>__<sanitized_tool>"（<=64 字符），
           避免 DB 旧缓存里的冒号/非法字符触发 HTTP 400。 */
        char llm_name[MF_MCP_LLM_TOOL_NAME_MAX + 1];
        mf_mcp_format_qualified_name(
            t->server_id,
            t->tool_name[0] ? t->tool_name : t->qualified_name,
            llm_name,
            sizeof(llm_name));
        char* qn = (char*)calloc(1, strlen(llm_name) + 1);
        if (!qn) {
            goto oom;
        }
        strcpy(qn, llm_name);

        char* desc = (char*)calloc(1, MF_MCP_TOOL_DESC_MAX);
        if (!desc) {
            free(qn);
            goto oom;
        }
        snprintf(desc,
                 MF_MCP_TOOL_DESC_MAX,
                 "%.511s",
                 t->description[0] ? t->description : "(MCP remote tool)");

        /* parameters_json：input_schema 是 DB 行 JSON 的字符串标量（双引擎契约），
           直接 parse 出的 yyjson_doc 与行文档无生命周期关系，可长期持有并由
           mcp_bridge_free_merged 释放。避免先 free 再建空对象的二次分配。 */
        csilk_json_t* params = NULL;
        if (t->input_schema[0]) {
            params = csilk_json_parse(t->input_schema);
            if (!params || mcp_schema_has_external_ref(t->input_schema)) {
                if (params) {
                    csilk_json_free(params);
                }
                params = csilk_json_object(); /* 解析失败或外部 $ref 退化为空 schema */
            }
        } else {
            params = csilk_json_object();
        }

        merged[off] = (csilk_ai_tool_t){
            .type = "function",
            .function =
                {
                           .name = qn,
                           .description = desc,
                           .parameters_json = params,
                           },
        };
        off++;
    }

    if (cached) {
        mf_mcp_server_tool_repo_free_list(cached, cached_count);
    }
    *out_count = total;
    return merged;

oom:
    /* 部分成功回滚：释放已填充条目（0..off-1）的堆指针 + 数组本身 */
    for (size_t k = 0; k < off; k++) {
        free((void*)merged[k].function.name);
        free((void*)merged[k].function.description);
        if (merged[k].function.parameters_json) {
            csilk_json_free((csilk_json_t*)merged[k].function.parameters_json);
        }
    }
    free(merged);
    if (cached) {
        mf_mcp_server_tool_repo_free_list(cached, cached_count);
    }
    *out_count = 0;
    return NULL;
}

void
mcp_bridge_free_merged(const csilk_ai_tool_t* arr, size_t count)
{
    if (!arr || count == 0) {
        return;
    }
    /* 数组内每条 name/description 为堆串、parameters_json 为堆 schema，统一深释放 */
    for (size_t i = 0; i < count; i++) {
        free((void*)arr[i].function.name);
        free((void*)arr[i].function.description);
        if (arr[i].function.parameters_json) {
            csilk_json_free((csilk_json_t*)arr[i].function.parameters_json);
        }
    }
    free((void*)arr);
}

/* ================================================================== */
/* dispatcher 路由目标：执行单个 "mcp__<id>__<tool>"（兼容旧 "mcp:<id>:<tool>"）调用 */
/* ================================================================== */

char*
mcp_bridge_dispatch(const ai_tool_context_t* ctx, const char* tool_name, const csilk_json_t* args)
{
    /* 1. 认证 */
    if (!ctx || ctx->user_id <= 0) {
        return strdup("{\"error\":\"unauthorized: unauthenticated user context\"}");
    }
    if (!tool_name || !tool_name[0]) {
        return strdup("{\"error\":\"missing tool name\"}");
    }

    /* 2. 解析 qualified name */
    int64_t server_id = 0;
    char    bare_tool[128] = {0};
    if (parse_mcp_qualified_name(tool_name, &server_id, bare_tool, sizeof(bare_tool)) != 0) {
        return strdup("{\"error\":\"malformed MCP tool name (expected mcp__<serverId>__<tool>)\"}");
    }

    /* 3. 取服务器配置（校验归属 + enabled） */
    mf_mcp_server_t server;
    memset(&server, 0, sizeof(server));
    int find_rc = mf_mcp_server_repo_find_by_id(ctx->pool, ctx->user_id, server_id, &server);
    if (find_rc == 1) {
        return mcp_err_response("mcp_server_unknown", "no such MCP server");
    }
    if (find_rc < 0) {
        return mcp_err_response("mcp_server_lookup_failed", NULL);
    }
    if (!server.enabled) {
        return mcp_err_response("mcp_server_disabled", NULL);
    }
    if (server.transport == MCP_TRANSPORT_STDIO && ctx->pool &&
        !mf_auth_repo_is_instance_admin(ctx->pool, ctx->user_id)) {
        return mcp_err_response("mcp_permission_denied", "stdio MCP server requires admin privilege");
    }

    /* 4. R-MCP 策略评估：按缓存 risk_level + mutation 需求权限 */
    mf_mcp_server_tool_t* cached = NULL;
    size_t                cached_count = 0;
    mf_mcp_server_tool_t* target = NULL;
    if (ctx->pool) {
        int rc = mf_mcp_server_tool_repo_load(
            ctx->pool, ctx->user_id, server_id, &cached, &cached_count);
        if (rc == 0 && cached) {
            for (size_t i = 0; i < cached_count; i++) {
                char cand[MF_MCP_LLM_TOOL_NAME_MAX + 1];
                mf_mcp_format_qualified_name(server_id, cached[i].tool_name, cand, sizeof(cand));
                if (strcmp(cached[i].tool_name, bare_tool) == 0 ||
                    strcmp(cand, tool_name) == 0 ||
                    strcmp(cached[i].qualified_name, tool_name) == 0) {
                    target = &cached[i];
                    snprintf(bare_tool, sizeof(bare_tool), "%s", cached[i].tool_name);
                    break;
                }
            }
        }
    }
    mf_mcp_server_tool_t anon = {0};
    if (!target) {
        /* 缓存未命中/未知工具：保守按 high 风险 + mutation 处理并触发策略确认门槛 */
        anon.is_mutation = true;
        snprintf(anon.risk_level, sizeof(anon.risk_level), "%s", "high");
        target = &anon;
    }

    ai_permission_level_t perm = mcp_perm_for_tool(target);
    ai_risk_level_t       risk = mcp_risk_string_to_level(target->risk_level);
    if (target->is_mutation) {
        risk = risk < AI_RISK_MEDIUM ? AI_RISK_MEDIUM : risk;
    }

    /* 权限校验（mutation 需 WRITE） */
    if (perm > AI_PERM_READ && !(ctx->permissions & (1u << perm))) {
        if (cached) {
            mf_mcp_server_tool_repo_free_list(cached, cached_count);
        }
        return strdup("{\"error\":\"mcp_permission_denied: write permission required\"}");
    }

    /* MCP 专属限频（设计 §5 rate_limited / §9 PICO_AGENT_MCP_RATE_PER_MIN）。
       独立于 ai_policy 全局 60/分 LRU；超限返回结构化 mcp_rate_limited。 */
    if (!mcp_rate_limit_check(ctx->user_id, mf_mcp_config_rate_per_min())) {
        if (cached) {
            mf_mcp_server_tool_repo_free_list(cached, cached_count);
        }
        return mcp_err_response("mcp_rate_limited", "MCP per-user rate limit exceeded");
    }

    /* 统一策略引擎评估（限流 + 确认）；二道门只读，频次已由 loop 外层计入 */
    ai_policy_decision_t* decision =
        ai_policy_evaluate_ex(ctx->user_id, ctx->session_id, tool_name, args, risk, false);
    if (!decision || !decision->allowed) {
        char reason_buf[256];
        if (decision && decision->reason[0]) {
            snprintf(reason_buf, sizeof(reason_buf), "%s", decision->reason);
        } else if (decision) {
            snprintf(reason_buf, sizeof(reason_buf), "%s", "blocked by policy");
        } else {
            snprintf(reason_buf, sizeof(reason_buf), "%s", "Policy rejection");
        }
        if (cached) {
            mf_mcp_server_tool_repo_free_list(cached, cached_count);
        }
        if (decision) {
            ai_policy_decision_free(decision);
        }
        csilk_json_t* err = csilk_json_object();
        csilk_json_add_string(err, "error", "policy_denied");
        csilk_json_add_string(err, "reason", reason_buf);
        size_t len = 0;
        char*  out = csilk_json_serialize(err, &len);
        csilk_json_free(err);
        return out ? out : strdup("{\"error\":\"policy check failed\"}");
    }
    if (decision->requires_confirmation) {
        if (cached) {
            mf_mcp_server_tool_repo_free_list(cached, cached_count);
        }
        ai_policy_decision_free(decision);
        return mcp_err_response("confirmation_required",
                                "MCP tool call requires explicit user confirmation");
    }
    ai_policy_decision_free(decision);
    if (cached) {
        mf_mcp_server_tool_repo_free_list(cached, cached_count);
        cached = NULL;
    }

    /* 5. 协作式取消：用户取消对话时不发起远端调用 */
    if (ctx->cancel_token && *ctx->cancel_token) {
        return mcp_err_response("mcp_cancelled", "MCP tool call cancelled");
    }

    /* 6. 获取客户端并握手（stdio 复用池内已 initialize 会话，池禁用/满退化 short-lived） */
    char             err[256] = {0};
    mf_mcp_client_t* c;
    int              pooled = 0;
    if (server.transport == MCP_TRANSPORT_STDIO) {
        c = mf_mcp_stdio_pool_acquire(ctx->user_id, server_id, &server, err, sizeof(err));
        if (!c) {
            const char* code = mcp_classify_error(err, server.transport);
            return mcp_err_response(code, err[0] ? err : "mcp stdio pool acquire failed");
        }
        pooled = 1; /* 池条目：后续 release 而非 free */
    } else {
        c = mf_mcp_client_new(&server);
        if (!c) {
            return mcp_err_response("mcp_client_alloc_failed", "mcp_client_alloc_failed");
        }
        if (mf_mcp_client_initialize(c, err, sizeof(err)) != 0) {
            const char* code = mcp_classify_error(err, server.transport);
            mf_mcp_client_free(c);
            return mcp_err_response(code, err[0] ? err : "mcp initialize failed");
        }
    }

    /* 序列化工具参数（args 为 NULL 时用局部空对象，serialize 不接管所有权须手动 free） */
    char* args_str = NULL;
    if (args) {
        size_t args_len = 0;
        args_str = csilk_json_serialize(args, &args_len);
    }
    if (!args_str) {
        csilk_json_t* empty = csilk_json_object();
        if (empty) {
            size_t empty_len = 0;
            args_str = csilk_json_serialize(empty, &empty_len);
            csilk_json_free(empty);
        }
        if (!args_str) {
            args_str = strdup("{}");
        }
    }

    mf_mcp_client_set_cancel_token(c, ctx->cancel_token);
    char* result = mf_mcp_client_call_tool(c, bare_tool, args_str, err, sizeof(err));
    mf_mcp_client_set_cancel_token(c, NULL);
    free(args_str);
    int call_failed = (result == NULL) || (err[0] != '\0');
    /* stdio 池条目：成功归还复用，失败/超时直接销毁子进程防止响应错位；HTTP short-lived 直接 free */
    if (pooled) {
        if (call_failed) {
            mf_mcp_stdio_pool_discard(c);
        } else {
            mf_mcp_stdio_pool_release(c);
        }
    } else {
        mf_mcp_client_free(c);
    }

    /* 7. 审计归档 */
    bool              is_err = (result != NULL) && ai_tool_result_is_error(result);
    ai_audit_record_t audit = {
        .stage = AI_AUDIT_STAGE_EXECUTION,
        .actor_id = ctx->user_id,
        .session_id = ctx->session_id,
        .risk = risk,
        .timestamp = (int64_t)time(NULL),
        .success = !is_err && !call_failed,
    };
    snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name);
    snprintf(audit.result_summary,
             sizeof(audit.result_summary),
             (is_err || call_failed) ? "MCP tool call failed" : "MCP tool call succeeded");
    ai_audit_log(&audit);

    /* 调用失败或空结果：产出结构化错误码供 LLM 区分失败类型（设计 §5） */
    if (call_failed) {
        if (result) {
            free(result);
        }
        const char* code = mcp_classify_error(err, server.transport);
        const char* msg = err[0] ? err : "empty MCP tool result";
        return mcp_err_response(code, msg);
    }
    return result ? result : mcp_err_response("mcp_remote_error", "empty MCP tool result");
}

/* ================================================================== */
/* controller /test + /refresh 实装                                   */
/* ================================================================== */

int
mcp_bridge_refresh_server(
    csilk_db_pool_t* pool, int64_t user_id, int64_t server_id, size_t* out_count, char** out_err)
{
    if (out_count) {
        *out_count = 0;
    }
    if (out_err) {
        *out_err = NULL;
    }
    if (!pool || user_id <= 0 || server_id <= 0) {
        if (out_err) {
            *out_err = strdup("invalid arguments");
        }
        return -1;
    }

    /* 取服务器配置（校验归属） */
    mf_mcp_server_t server;
    memset(&server, 0, sizeof(server));
    int find_rc = mf_mcp_server_repo_find_by_id(pool, user_id, server_id, &server);
    if (find_rc == 1) {
        if (out_err) {
            *out_err = strdup("no such MCP server");
        }
        return -1;
    }
    if (find_rc < 0) {
        if (out_err) {
            *out_err = strdup("mcp_server_lookup_failed");
        }
        return -1;
    }
    if (server.transport == MCP_TRANSPORT_STDIO &&
        !mf_auth_repo_is_instance_admin(pool, user_id)) {
        if (out_err) {
            *out_err = strdup("stdio MCP server requires admin privilege");
        }
        return -1;
    }

    /* 建立客户端 → initialize → tools/list */
    mf_mcp_client_t* c = mf_mcp_client_new(&server);
    if (!c) {
        if (out_err) {
            *out_err = strdup("mcp_client_alloc_failed");
        }
        return -1;
    }

    char err[256] = {0};
    if (mf_mcp_client_initialize(c, err, sizeof(err)) != 0) {
        const char* msg = err[0] ? err : "mcp initialize failed";
        mf_mcp_client_free(c);
        if (out_err) {
            *out_err = strdup(msg);
        }
        return -1;
    }

    mf_mcp_server_tool_t* tools = NULL;
    size_t                count = 0;
    int                   list_rc = mf_mcp_client_list_tools(c, server_id, user_id, &tools, &count);
    mf_mcp_client_free(c);

    if (list_rc != 0) {
        if (tools) {
            free(tools);
        }
        if (out_err) {
            *out_err = strdup("tools/list failed");
        }
        return -1;
    }

    /* 回写缓存 + discovered_at */
    int upsert_rc = mf_mcp_server_tool_repo_upsert(pool, user_id, server_id, tools, count);
    if (tools) {
        free(tools);
    }
    if (upsert_rc != 0) {
        if (out_err) {
            *out_err = strdup("failed to upsert tool cache");
        }
        return -1;
    }

    /* 更新服务器 discovered_at（失败不致命，工具缓存已成功） */
    if (mf_mcp_server_repo_touch_discovered(pool, user_id, server_id) != 0) {
        /* 非致命 */
    }

    if (out_count) {
        *out_count = count;
    }
    return 0;
}

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>

#include "services/ai/policy/rate_limit.h"

/* MCP 专属限频实例状态与锁；实例由 mcp_rate_limit_check 惰性构造（s_mcp_rate_lock 保护）。
   与 ai_policy 全局 60/分限频是两个独立实例，职责边界见 rate_limit.h。 */
extern ai_rate_limit_t* s_mcp_rate_limit;
extern pthread_mutex_t  s_mcp_rate_lock;

/* 返回 true 表示限频通过；false 表示触发限流（调用方应拒绝）。
   limit_per_min <= 0 表示未启用 MCP 专属限频，直接放行。
   复用共享组件 ai_rate_limit_t（消除与 policy.c 双实例的重复实现）。 */
static bool
mcp_rate_limit_check(int64_t user_id, int limit_per_min)
{
    if (user_id <= 0 || limit_per_min <= 0) {
        return true;
    }

    pthread_mutex_lock(&s_mcp_rate_lock);
    if (!s_mcp_rate_limit) {
        s_mcp_rate_limit = ai_rate_limit_new(); /* 首次使用惰性构造 */
    }
    bool ok = s_mcp_rate_limit
                  ? ai_rate_limit_check(s_mcp_rate_limit, user_id, limit_per_min, true)
                  : true; /* OOM：保守放行，不放大拒绝 */
    pthread_mutex_unlock(&s_mcp_rate_lock);
    return ok;
}

/* ================================================================== */
/* 工具缓存 TTL（设计 §9 PICO_AGENT_MCP_CACHE_TTL）
 * fetched_at 为空或解析失败时保守保留（不跳过）。
 * ================================================================== */
static bool
mcp_tool_is_stale(const mf_mcp_server_tool_t* tool, int cache_ttl_sec)
{
    if (cache_ttl_sec <= 0) {
        return false; /* 未启用 TTL，不过期 */
    }
    if (!tool->fetched_at[0]) {
        return false; /* 无时间戳，保守保留 */
    }
    struct tm tm_buf;
    memset(&tm_buf, 0, sizeof(tm_buf));
    const char* parsed_end = strptime(tool->fetched_at, "%Y-%m-%d %H:%M:%S", &tm_buf);
    if (!parsed_end || tm_buf.tm_year == 0) {
        return false;                                         /* 解析失败/空，保守保留 */
    }
    time_t fetched = timegm(&tm_buf);
    if (fetched == (time_t)-1) {
        return false;
    }
    return (time(NULL) - fetched) > (time_t)cache_ttl_sec;
}

/* ================================================================== */
/* 解析 "mcp__<serverId>__<toolName>"（兼容旧 "mcp:<serverId>:<toolName>"） */
/* ================================================================== */

/*
 * 返回 0 表示解析成功；1 表示格式不符。
 * tool_buf 至少 128 字节；server_id 为解析出的 64 位整数。
 */
static int
parse_mcp_qualified_name(const char* qualified,
                         int64_t*    out_server_id,
                         char*       out_tool,
                         size_t      out_tool_sz)
{
    if (!qualified || !out_server_id || !out_tool || out_tool_sz == 0) {
        return 1;
    }
    if (strncmp(qualified, "mcp__", 5) == 0) {
        const char* after_prefix = qualified + 5;
        char        id_buf[32] = {0};
        size_t      i = 0;
        while (after_prefix[i] >= '0' && after_prefix[i] <= '9' && i < sizeof(id_buf) - 1) {
            id_buf[i] = after_prefix[i];
            i++;
        }
        if (i == 0 || after_prefix[i] != '_' || after_prefix[i + 1] != '_') {
            return 1;
        }
        *out_server_id = strtoll(id_buf, NULL, 10);
        const char* tool_start = after_prefix + i + 2;
        if (!tool_start[0]) {
            return 1;
        }
        strncpy(out_tool, tool_start, out_tool_sz - 1);
        out_tool[out_tool_sz - 1] = '\0';
        return 0;
    }
    if (strncmp(qualified, "mcp:", 4) == 0) {
        const char* after_prefix = qualified + 4;
        char        id_buf[32] = {0};
        size_t      i = 0;
        while (after_prefix[i] && after_prefix[i] != ':' && i < sizeof(id_buf) - 1) {
            id_buf[i] = after_prefix[i];
            i++;
        }
        if (i == 0 || after_prefix[i] != ':') {
            return 1; /* 缺少第二个冒号 */
        }
        *out_server_id = strtoll(id_buf, NULL, 10);

        const char* tool_start = after_prefix + i + 1;
        if (!tool_start[0]) {
            return 1; /* 空工具名 */
        }
        strncpy(out_tool, tool_start, out_tool_sz - 1);
        out_tool[out_tool_sz - 1] = '\0';
        return 0;
    }
    return 1;
}

/* 把 risk_level 字符串映射为 ai_risk_level_t；未知/空 → AI_RISK_LOW */
static ai_risk_level_t
mcp_risk_string_to_level(const char* s)
{
    if (!s || !s[0]) {
        return AI_RISK_LOW;
    }
    if (strcasecmp(s, "high") == 0) {
        return AI_RISK_HIGH;
    }
    if (strcasecmp(s, "critical") == 0) {
        return AI_RISK_CRITICAL;
    }
    if (strcasecmp(s, "medium") == 0) {
        return AI_RISK_MEDIUM;
    }
    return AI_RISK_LOW;
}

/* 把权限需求映射为 ai_permission_level_t；mutation 工具需 WRITE。 */
static ai_permission_level_t
mcp_perm_for_tool(const mf_mcp_server_tool_t* tool)
{
    return tool->is_mutation ? AI_PERM_WRITE : AI_PERM_READ;
}

/* 将 client 层的通用错误串映射为设计 §5 定义的结构化 LLM 可见错误码。
   8 类中 transport_down/timeout/auth_failed/remote_error 由 client 错误串特征 +
   transport 类型推断；未知特征兜底 remote_error。
   必要注释：client 仅返回不透明 err 串，需在此分类供 LLM 区分"远端超时"与"认证失败"。 */
static const char*
mcp_classify_error(const char* err, int transport)
{
    if (!err || !err[0]) {
        return "mcp_remote_error";
    }
    /* HTTP 4xx 认证/授权类 */
    if (strstr(err, "401") || strstr(err, "403") || strstr(err, "unauthorized") ||
        strstr(err, "forbidden") || strstr(err, "auth failed")) {
        return "mcp_auth_failed";
    }
    /* 超时特征（curl 28 / stdio 预算耗尽） */
    if (strstr(err, "timeout") || strstr(err, "timed out") || strstr(err, "curl 28")) {
        return "mcp_timeout";
    }
    /* 传输层断连/子进程未回流（transport_down） */
    if (strstr(err, "transport") || strstr(err, "curl init") ||
        strstr(err, "produced no response") || strstr(err, "write failed") ||
        strstr(err, "read failed") || strstr(err, "fork failed") || strstr(err, "pipe()") ||
        strstr(err, "broken pipe") || strstr(err, "POLLNVAL") || strstr(err, "connect")) {
        return "mcp_transport_down";
    }
    /* 远端返回了响应但非有效 JSON / 非 2xx */
    if (strstr(err, "not valid JSON") || strstr(err, "invalid JSON") || strstr(err, "no result") ||
        strstr(err, "http=")) {
        return "mcp_remote_error";
    }
    /* 参数 schema 校验失败（client 侧 schema 问题） */
    if (strstr(err, "schema")) {
        return "mcp_schema_invalid";
    }
    (void)transport;
    return "mcp_remote_error";
}

/* 组装 {error:code, detail:msg} 并返回堆串（调用方 free）。 */
static char*
mcp_err_response(const char* code, const char* detail)
{
    csilk_json_t* eo = csilk_json_object();
    if (!eo) {
        return NULL;
    }
    csilk_json_add_string(eo, "error", code ? code : "mcp_remote_error");
    if (detail && detail[0]) {
        csilk_json_add_string(eo, "detail", detail);
    }
    size_t len = 0;
    char*  out = csilk_json_serialize(eo, &len);
    csilk_json_free(eo);
    if (out) {
        return out;
    }
    /* serialize OOM：退化为静态安全串（堆分配供调用方 free） */
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"error\":\"%s\"}", code ? code : "mcp_remote_error");
    return strdup(buf);
}

/* ================================================================== */
/* 工具定义合并                                                       */
/* ================================================================== */

/* 检测 schema 是否含外部 $ref（http/https/urn 等 LLM 无法解析的引用）。
   直接读取原始 schema 字符串而非 csilk_json_t 视图：视图借用 TLS scratch ring
   buffer（深度嵌套时会环绕覆写旧槽位），且 $ref 只能以顶层/嵌套键名形式
   出现在 object 中，文本扫描 "$ref" 键即可准确判定。
   csilk JSON API 无 remove，故策略：发现外部 $ref 时整个 schema 退化为空
   对象（外部引用对 LLM 无意义且可能有恶意 schema），保留内部 # 引用。
   design §15④ $ref 白名单。 */
static bool
mcp_schema_has_external_ref(const char* schema_json)
{
    if (!schema_json || !schema_json[0]) {
        return false;
    }
    const char* p = schema_json;
    while ((p = strstr(p, "\"$ref\"")) != NULL) {
        /* 定位紧随其后的字符串值 */
        const char* v = p + 6; /* 跳过 "\"$ref\"" */
        while (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r') {
            v++;
        }
        if (*v == ':') {
            v++;
            while (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r') {
                v++;
            }
            if (*v == '"') {
                v++;
                if (*v && *v != '#') {
                    return true; /* 外部引用（http/https/urn 等） */
                }
            }
        }
        p += 6;
    }
    return false;
}

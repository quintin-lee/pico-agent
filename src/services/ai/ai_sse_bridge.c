#include "services/ai/ai_service_internal.h"
#include "services/ai/runner/runner_broker.h"
#include "services/ai/memory/user_memory.h"
#include "services/ai/model/provider.h"
#include "common/http_safety.h"

/**
 * @brief 发送 done 事件（携带终止原因与用量统计，供前端展示 tokens/成本/耗时）
 * @return mf_sse_send 的返回值（<0 表示客户端已断开）
 */
static int
send_done(csilk_ctx_t* c, const ai_runtime_stats_t* stats)
{
    char        payload[384];
    const char* fr = (stats && stats->finish_reason[0]) ? stats->finish_reason : "stop";
    if (stats) {
        snprintf(payload,
                 sizeof(payload),
                 "{\"finish_reason\":\"%s\",\"prompt_tokens\":%d,\"completion_tokens\":%d,"
                 "\"total_tokens\":%d,\"cost_usd\":%.6f,\"elapsed_ms\":%lld,"
                 "\"iterations\":%d,\"tool_calls\":%d}",
                 fr,
                 stats->prompt_tokens,
                 stats->completion_tokens,
                 stats->total_tokens,
                 stats->total_cost,
                 (long long)stats->elapsed_ms,
                 stats->iterations_done,
                 stats->tool_calls_count);
    } else {
        snprintf(payload, sizeof(payload), "{\"finish_reason\":\"%s\"}", fr);
    }
    return mf_sse_send(c, "done", payload);
}

static void
format_friendly_error(const char* raw_err, char* out_buf, size_t out_cap)
{
    if (!raw_err || !raw_err[0]) {
        snprintf(out_buf, out_cap, "AI 请求失败");
        return;
    }
    if (strstr(raw_err, "401") || strstr(raw_err, "Unauthorized")) {
        snprintf(out_buf,
                 out_cap,
                 "API Key 无效或未配置 (HTTP 401)，请前往「设置 - AI 助手」检查并配置有效 API Key");
    } else if (strstr(raw_err, "404") || strstr(raw_err, "Not Found")) {
        snprintf(
            out_buf, out_cap, "模型不存在或接口地址错误 (HTTP 404)，请检查模型名称和 Base URL");
    } else if (strstr(raw_err, "429")) {
        snprintf(out_buf, out_cap, "请求过于频繁或额度不足 (HTTP 429)，请检查账户额度或稍后重试");
    } else {
        strncpy(out_buf, raw_err, out_cap - 1);
        out_buf[out_cap - 1] = '\0';
    }
}

/**
 * @brief 发送 error 事件（携带结构化错误码，便于前端分型提示）
 * @return mf_sse_send 的返回值（<0 表示客户端已断开）
 */
static int
send_error(csilk_ctx_t* c, const char* err, int code)
{
    char friendly_err[512];
    format_friendly_error(err, friendly_err, sizeof(friendly_err));
    csilk_json_t* d = csilk_json_object();
    csilk_json_add_number(d, "code", code);
    csilk_json_add_string(d, "message", friendly_err);
    size_t slen = 0;
    char*  s = csilk_json_serialize(d, &slen);
    int    rc = mf_sse_send(c, "error", s ? s : "");
    free(s);
    csilk_json_free(d);
    return rc;
}

/**
 * @brief 统一处理 SSE 发送结果：写失败（<0）即认定客户端断开并置位协作取消标志
 *
 * @note 尽力而为：csilk 处理器同步执行在事件循环线程上，libuv 的写完成回调需等循环
 *       恢复运行才会触发，因此处理器阻塞期间本检测未必能及时发现断开。Runtime 会在
 *       每个流式分块与每轮开始检查该标志，一旦置位立即停止后续轮次与工具执行。
 */
static void
sse_note_send_result(sse_bridge_t* b, int send_rc)
{
    if (send_rc < 0 && b && b->cancel_token) {
        if (!*(b->cancel_token)) {
            CSILK_LOG_I("SSE: client disconnected (send rc=%d), cancelling runtime", send_rc);
        }
        *(b->cancel_token) = true;
    }
}

void
mf_ai_sse_bridge_text_chunk(const char* delta, void* udata)
{
    sse_bridge_t* b = (sse_bridge_t*)udata;
    if (!delta || !b || !b->ctx) {
        return;
    }
    if (!b->sse_initialized) {
        mf_sse_init(b->ctx);
        clock_gettime(CLOCK_MONOTONIC, &b->last_send_time);
        b->sse_initialized = 1;
    }
    if (b->trace) {
        ai_trace_record_first_token(b->trace);
        ai_trace_append_output(b->trace, delta);
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long elapsed_ms = (now.tv_sec - b->last_send_time.tv_sec) * 1000 +
                      (now.tv_nsec - b->last_send_time.tv_nsec) / 1000000;
    if (elapsed_ms >= 15000) {
        sse_note_send_result(b, mf_sse_send(b->ctx, NULL, NULL));
    }

    struct timespec real_now;
    clock_gettime(CLOCK_REALTIME, &real_now);
    int64_t   ts_ms = (int64_t)real_now.tv_sec * 1000 + (real_now.tv_nsec / 1000000);
    struct tm tm_buf;
    localtime_r(&real_now.tv_sec, &tm_buf);
    char time_str[64];
    int  ms = (int)(real_now.tv_nsec / 1000000);
    snprintf(time_str,
             sizeof(time_str),
             "%04d-%02d-%02d %02d:%02d:%02d.%03d",
             tm_buf.tm_year + 1900,
             tm_buf.tm_mon + 1,
             tm_buf.tm_mday,
             tm_buf.tm_hour,
             tm_buf.tm_min,
             tm_buf.tm_sec,
             ms);

    char   stack_buf[4096];
    char*  target_buf = stack_buf;
    size_t dlen = strlen(delta);
    size_t max_needed = dlen * 6 + 128;

    if (max_needed > sizeof(stack_buf)) {
        if (b->arena) {
            target_buf = (char*)csilk_arena_alloc(b->arena, max_needed);
        } else {
            target_buf = (char*)malloc(max_needed);
        }
        if (!target_buf) {
            return;
        }
    }

    int written = snprintf(target_buf, max_needed, "{\"content\":\"");
    if (written > 0 && (size_t)written < max_needed) {
        int esc_len =
            ai_json_escape_fast(delta, dlen, target_buf + written, max_needed - written - 64);
        if (esc_len >= 0) {
            written += esc_len;
            snprintf(target_buf + written,
                     max_needed - written,
                     "\",\"timestamp\":%lld,\"time\":\"%s\"}",
                     (long long)ts_ms,
                     time_str);
            sse_note_send_result(b, mf_sse_send(b->ctx, "delta", target_buf));
        }
    }

    if (target_buf != stack_buf && !b->arena) {
        free(target_buf);
    }
    b->last_send_time = now;
}

void
mf_ai_sse_bridge_thinking_chunk(const char* delta, void* udata)
{
    sse_bridge_t* b = (sse_bridge_t*)udata;
    if (!delta || !b || !b->ctx) {
        return;
    }
    if (!b->sse_initialized) {
        mf_sse_init(b->ctx);
        clock_gettime(CLOCK_MONOTONIC, &b->last_send_time);
        b->sse_initialized = 1;
    }
    if (b->trace) {
        ai_trace_record_first_token(b->trace);
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long elapsed_ms = (now.tv_sec - b->last_send_time.tv_sec) * 1000 +
                      (now.tv_nsec - b->last_send_time.tv_nsec) / 1000000;
    if (elapsed_ms >= 15000) {
        sse_note_send_result(b, mf_sse_send(b->ctx, NULL, NULL));
    }

    struct timespec real_now;
    clock_gettime(CLOCK_REALTIME, &real_now);
    int64_t   ts_ms = (int64_t)real_now.tv_sec * 1000 + (real_now.tv_nsec / 1000000);
    struct tm tm_buf;
    localtime_r(&real_now.tv_sec, &tm_buf);
    char time_str[64];
    int  ms = (int)(real_now.tv_nsec / 1000000);
    snprintf(time_str,
             sizeof(time_str),
             "%04d-%02d-%02d %02d:%02d:%02d.%03d",
             tm_buf.tm_year + 1900,
             tm_buf.tm_mon + 1,
             tm_buf.tm_mday,
             tm_buf.tm_hour,
             tm_buf.tm_min,
             tm_buf.tm_sec,
             ms);

    char   stack_buf[4096];
    char*  target_buf = stack_buf;
    size_t dlen = strlen(delta);
    size_t max_needed = dlen * 6 + 128;

    if (max_needed > sizeof(stack_buf)) {
        if (b->arena) {
            target_buf = (char*)csilk_arena_alloc(b->arena, max_needed);
        } else {
            target_buf = (char*)malloc(max_needed);
        }
        if (!target_buf) {
            return;
        }
    }

    int written = snprintf(target_buf, max_needed, "{\"content\":\"");
    if (written > 0 && (size_t)written < max_needed) {
        int esc_len =
            ai_json_escape_fast(delta, dlen, target_buf + written, max_needed - written - 64);
        if (esc_len >= 0) {
            written += esc_len;
            snprintf(target_buf + written,
                     max_needed - written,
                     "\",\"timestamp\":%lld,\"time\":\"%s\"}",
                     (long long)ts_ms,
                     time_str);
            sse_note_send_result(b, mf_sse_send(b->ctx, "thinking", target_buf));
        }
    }

    if (target_buf != stack_buf && !b->arena) {
        free(target_buf);
    }
    b->last_send_time = now;
}

void
mf_ai_sse_bridge_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    sse_bridge_t* b = (sse_bridge_t*)udata;
    if (!b || !b->ctx) {
        return;
    }
    if (!b->sse_initialized) {
        mf_sse_init(b->ctx);
        clock_gettime(CLOCK_MONOTONIC, &b->last_send_time);
        b->sse_initialized = 1;
    }
    csilk_json_t* evt = csilk_json_object();
    csilk_json_add_string(evt, "id", id ? id : "");
    csilk_json_add_string(evt, "name", name ? name : "");
    csilk_json_add_string(evt, "arguments", args_json ? args_json : "");
    size_t ev_len = 0;
    char*  ev_str = csilk_json_serialize(evt, &ev_len);
    sse_note_send_result(b, mf_sse_send(b->ctx, "tool_call", ev_str ? ev_str : ""));
    free(ev_str);
    csilk_json_free(evt);
}

void
mf_ai_sse_bridge_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    sse_bridge_t* b = (sse_bridge_t*)udata;
    if (!b || !b->ctx) {
        return;
    }
    if (!b->sse_initialized) {
        mf_sse_init(b->ctx);
        clock_gettime(CLOCK_MONOTONIC, &b->last_send_time);
        b->sse_initialized = 1;
    }
    csilk_json_t* evt = csilk_json_object();
    csilk_json_add_string(evt, "tool_call_id", id ? id : "");
    csilk_json_add_string(evt, "name", name ? name : "");
    csilk_json_t* parsed = csilk_json_parse(result_json ? result_json : "{}");
    if (parsed) {
        csilk_json_add_object(evt, "result", parsed);
    } else {
        csilk_json_add_string(evt, "result", result_json ? result_json : "");
    }
    size_t ev_len = 0;
    char*  ev_str = csilk_json_serialize(evt, &ev_len);
    sse_note_send_result(b, mf_sse_send(b->ctx, "tool_result", ev_str ? ev_str : ""));
    free(ev_str);
    csilk_json_free(evt);
}

void
mf_ai_sse_bridge_error(const ai_runtime_status_t* status, void* udata)
{
    sse_bridge_t* b = (sse_bridge_t*)udata;
    if (!b || !b->ctx) {
        return;
    }
    if (!b->sse_initialized) {
        mf_sse_init(b->ctx);
        b->sse_initialized = 1;
    }
    const char* emsg =
        (status && status->detail[0])
            ? status->detail
            : ((status && status->message[0]) ? status->message : "AI request failed");
    sse_note_send_result(b, send_error(b->ctx, emsg, status ? status->code : 0));
}

void
mf_ai_sse_bridge_done(const ai_runtime_stats_t* stats, void* udata)
{
    sse_bridge_t* b = (sse_bridge_t*)udata;
    if (!b || !b->ctx) {
        return;
    }
    if (!b->sse_initialized) {
        mf_sse_init(b->ctx);
        b->sse_initialized = 1;
    }
    sse_note_send_result(b, send_done(b->ctx, stats));
}

/**
 * @brief 消息落库后向前端回传真实数据库 ID
 * @description 前端本地消息使用 Date.now() 占位 ID，编辑重发需要以此 ID 截断服务端历史；
 *              id 以字符串序列化，复用前端 SSE 解析器已有的 id 字段映射
 */
void
mf_ai_sse_bridge_message_persisted(const char* role, int64_t message_id, void* udata)
{
    sse_bridge_t* b = (sse_bridge_t*)udata;
    if (!b || !b->ctx || !role || message_id <= 0) {
        return;
    }
    if (!b->sse_initialized) {
        mf_sse_init(b->ctx);
        b->sse_initialized = 1;
    }
    char payload[96];
    snprintf(payload, sizeof(payload), "{\"id\":\"%lld\"}", (long long)message_id);
    sse_note_send_result(
        b,
        mf_sse_send(b->ctx,
                    strcmp(role, "user") == 0 ? "user_message_id" : "assistant_message_id",
                    payload));
}

void
mf_ai_sse_bridge_tool_output(const char* call_id,
                             const char* stream,
                             const char* chunk,
                             void*       udata)
{
    sse_bridge_t* b = (sse_bridge_t*)udata;
    if (!b || !b->ctx || !chunk || !chunk[0]) {
        return;
    }
    if (!b->sse_initialized) {
        mf_sse_init(b->ctx);
        b->sse_initialized = 1;
    }
    csilk_json_t* evt = csilk_json_object();
    csilk_json_add_string(evt, "tool_call_id", call_id ? call_id : "");
    csilk_json_add_string(evt, "stream", stream ? stream : "stdout");
    csilk_json_add_string(evt, "chunk", chunk);
    size_t len = 0;
    char*  s = csilk_json_serialize(evt, &len);
    sse_note_send_result(b, mf_sse_send(b->ctx, "tool_output", s ? s : ""));
    free(s);
    csilk_json_free(evt);
}

void
mf_ai_sse_bridge_file_diff(const char* call_id,
                           const char* path,
                           const char* diff_text,
                           void*       udata)
{
    sse_bridge_t* b = (sse_bridge_t*)udata;
    if (!b || !b->ctx || !diff_text || !diff_text[0]) {
        return;
    }
    if (!b->sse_initialized) {
        mf_sse_init(b->ctx);
        b->sse_initialized = 1;
    }
    csilk_json_t* evt = csilk_json_object();
    csilk_json_add_string(evt, "tool_call_id", call_id ? call_id : "");
    csilk_json_add_string(evt, "path", path ? path : "");
    csilk_json_add_string(evt, "diff", diff_text);
    size_t len = 0;
    char*  s = csilk_json_serialize(evt, &len);
    sse_note_send_result(b, mf_sse_send(b->ctx, "tool_diff", s ? s : ""));
    free(s);
    csilk_json_free(evt);
}

int
mf_ai_sse_bridge_approval_request(const ai_approval_request_t* req,
                                  ai_approval_decision_t*      out_decision,
                                  char*                        out_feedback,
                                  size_t                       feedback_cap,
                                  void*                        udata)
{
    sse_bridge_t* b = (sse_bridge_t*)udata;
    if (!b || !b->ctx || !req || !out_decision) {
        return -1;
    }
    if (!b->sse_initialized) {
        mf_sse_init(b->ctx);
        b->sse_initialized = 1;
    }
    csilk_json_t* evt = csilk_json_object();
    csilk_json_add_string(evt, "request_id", req->request_id);
    csilk_json_add_string(evt, "tool_name", req->tool_name);
    csilk_json_add_string(evt, "summary", req->summary);
    csilk_json_add_string(evt, "command", req->command);
    csilk_json_add_string(evt, "path", req->path);
    csilk_json_add_string(evt, "reason", req->reason);
    csilk_json_add_string(evt, "diff_preview", req->diff_preview);
    size_t len = 0;
    char*  s = csilk_json_serialize(evt, &len);
    int    send_rc = mf_sse_send(b->ctx, "approval_request", s ? s : "");
    sse_note_send_result(b, send_rc);
    free(s);
    csilk_json_free(evt);
    if (send_rc < 0) {
        *out_decision = AI_APPROVAL_DENY;
        return -1;
    }
    return runner_approval_wait(b->user_id,
                                b->session_id,
                                req,
                                b->cancel_token,
                                120000,
                                out_decision,
                                out_feedback,
                                feedback_cap);
}

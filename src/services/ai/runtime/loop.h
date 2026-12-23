#pragma once
#include "csilk/csilk.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/error.h"
#include "services/ai/runtime/limits.h"
#include "services/ai/coding/coding_types.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void (*on_text_chunk)(const char* chunk, void* udata);
    void (*on_thinking_chunk)(const char* chunk, void* udata);
    void (*on_tool_call)(const char* id, const char* name, const char* args_json, void* udata);
    void (*on_tool_result)(const char* id, const char* name, const char* result_json, void* udata);
    void (*on_error)(const ai_runtime_status_t* status, void* udata);
    /** 模型调用失败自动重试通知回调（attempt 为 1..max_retries，可为 NULL） */
    void (*on_retry)(int attempt, int max_retries, int delay_ms, const char* reason, void* udata);
    void (*on_done)(const ai_runtime_stats_t* stats, void* udata);
    /** 消息持久化完成回调（assistant 落库后携带真实数据库 ID，可为 NULL） */
    void (*on_message_persisted)(const char* role, int64_t message_id, void* udata);
    /** Coding 工具实时输出回调（stdout/stderr，可为 NULL） */
    void (*on_tool_output_chunk)(const char* call_id, const char* stream, const char* chunk, void* udata);
    /** Coding 工具循环内阻塞式审批回调（返回 0 表示已写入 out_decision，可为 NULL） */
    int (*on_approval_request)(const ai_approval_request_t* req,
                               ai_approval_decision_t*      out_decision,
                               char*                        out_feedback,
                               size_t                       feedback_cap,
                               void*                        udata);
    /** Coding 文件补丁 diff 回调（可为 NULL） */
    void (*on_file_diff)(const char* call_id, const char* path, const char* diff_text, void* udata);
    /** Coding 任务计划更新回调（可为 NULL） */
    void (*on_plan_update)(const char* call_id, const char* plan_json, void* udata);
    /** Coding 结构化用户问答回调（request_user_input，返回 0 表示已写入 out_answers_json，可为 NULL） */
    int (*on_user_input_request)(const char* call_id,
                                 const char* questions_json,
                                 char*       out_answers_json,
                                 size_t      answers_cap,
                                 void*       udata);
    /** 轮中 Steering 轮询回调（每批工具执行完毕后调用；返回 true 且写入非空 out_msg 时立即注入 user 消息） */
    bool (*on_steer_poll)(char* out_msg, size_t cap, void* udata);
    /** 上下文压缩事件回调（mid_turn / overflow / auto / manual，可为 NULL） */
    void (*on_compact)(const char* trigger,
                       const char* strategy,
                       size_t      messages_compacted,
                       size_t      tokens_before,
                       size_t      tokens_after,
                       const char* summary,
                       void*       udata);
} ai_runtime_callbacks_t;

typedef struct {
    char*               final_content; /**< 最终文本输出 (需调用方 free) */
    ai_runtime_status_t status;        /**< 执行状态 */
    ai_runtime_stats_t  stats;         /**< 运行指标 */
} ai_runtime_result_t;

/**
 * @brief 执行统一 AI Runtime 流式/事件驱动 Agent 循环
 * @param pool 数据库连接池（可为 NULL）
 * @param ctx 运行时上下文容器
 * @param cbs 事件回调函数集合
 * @param user_data 传递给回调的用户数据指针
 * @return ai_runtime_status_t 终态状态对象
 */
ai_runtime_status_t ai_runtime_execute_stream(csilk_db_pool_t*              pool,
                                              ai_runtime_context_t*         ctx,
                                              const ai_runtime_callbacks_t* cbs,
                                              void*                         user_data);

/**
 * @brief 执行统一 AI Runtime 同步阻塞 Agent 循环
 * @param pool 数据库连接池（可为 NULL）
 * @param ctx 运行时上下文容器
 * @param out_trace [out] 可选输出参数。当 ctx->trace 为 NULL 时，Runtime 自动创建的
 *                  trace 所有权转交给调用方（通过 *out_trace 返回，调用方负责
 *                  ai_trace_free）；若 ctx->trace 已设置则 *out_trace = ctx->trace
 *                  （所有权不转移，调用方不释放）。传 NULL 表示丢弃自动创建的 trace。
 * @return ai_runtime_result_t 包含完整输出文本与执行指标的返回对象
 */
ai_runtime_result_t
ai_runtime_execute(csilk_db_pool_t* pool, ai_runtime_context_t* ctx, ai_trace_t** out_trace);

/**
 * @brief 同步执行并额外转发工具事件回调（文本收集仍由内部完成）。
 */
ai_runtime_result_t ai_runtime_execute_with_callbacks(csilk_db_pool_t*              pool,
                                                      ai_runtime_context_t*         ctx,
                                                      const ai_runtime_callbacks_t* extra_cbs,
                                                      void*                         extra_udata,
                                                      ai_trace_t**                  out_trace);

/**
 * @brief 判断工具是否属于无数据库依赖的无状态网络工具
 */
bool is_stateless_network_tool(const char* name);

/**
 * @brief 判断工具调用批次是否符合全量并行分发条件
 */
bool ai_parallel_batch_eligible(const char* const* names, size_t count);

typedef struct {
    size_t start;
    size_t count;
    bool   parallel;
} ai_tool_dispatch_run_t;

/**
 * @brief Partition a sequence of tool calls into maximal consecutive parallel
 *        read-only runs (>=2 eligible calls) and serial barrier runs (size 1).
 * @param eligible Array of length n_calls where eligible[i] indicates call i is
 *                 parallel-safe and needs no interactive approval.
 * @param n_calls  Total tool calls.
 * @param out_runs Caller-provided array of size at least n_calls.
 * @return Number of runs written to out_runs.
 */
size_t ai_loop_partition_tool_runs(const bool*             eligible,
                                   size_t                  n_calls,
                                   ai_tool_dispatch_run_t* out_runs);

/**
 * @brief Parse optional Retry-After / "try again in Xs" hint from an error message (in ms),
 *        or return -1 if none found.
 */
long ai_loop_parse_retry_after_ms(const char* emsg);

/**
 * @brief Compute retry backoff delay in ms with optional Retry-After override and bounded jitter.
 *        jitter_unit in [0.0, 1.0] scales jitter deterministically (pass < 0 for automatic PRNG jitter).
 */
long ai_loop_compute_retry_delay_ms(int attempt, const char* emsg, double jitter_unit);

/**
 * @brief 并发/串行执行双工具批次（测试与高层辅助）
 */
int ai_tools_execute_parallel_batch(int64_t             user_id,
                                    int64_t             session_id,
                                    const char*         name1,
                                    const csilk_json_t* a1,
                                    const char*         name2,
                                    const csilk_json_t* a2,
                                    char**              out1,
                                    char**              out2);

/* 兼容旧签名 */
typedef void (*ai_stream_chunk_cb)(const char* chunk, void* user_data);
typedef struct {
    int64_t            user_id;
    int64_t            session_id;
    const char*        user_prompt;
    const char*        provider_id;
    const char*        model_name;
    int                max_turns;
    ai_stream_chunk_cb on_chunk;
    void*              user_data;
} ai_loop_options_t;

char* ai_runtime_run_loop(csilk_db_pool_t* pool, const ai_loop_options_t* opts, ai_trace_t* trace);

/**
 * @brief 对来自外部工具的不受信任内容进行结构化 XML 隔离封装并转义闭合标签
 */
char* ai_sanitize_untrusted_content(const char* tool_name, const char* raw_content);

/**
 * @brief 移除或防御 Markdown 中可能用于隐式数据外带的图片链接 ![...](...)
 */
char* ai_strip_markdown_images(const char* text);

/**
 * @brief 获取防外部 Prompt 注入的系统级安全指令
 */
const char* ai_get_security_guardrail_prompt(void);

/**
 * @brief 获取面向本地 Coding Agent 的纯净防 Prompt 注入安全指令（不含财务业务约束）
 */
const char* ai_get_coding_security_guardrail_prompt(void);

#ifdef __cplusplus
}
#endif

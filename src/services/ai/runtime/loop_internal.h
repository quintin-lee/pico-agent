/**
 * @file loop_internal.h
 * @brief loop.c 拆分后的内部共享类型与跨模块函数声明。
 *
 * 四个实现文件：
 *   loop_env.c         — 环境准备/清理、技能 L1 prompt、消息组装、trace 结算
 *   loop_safety.c      — 工具结果裁剪、不受信任内容隔离、Markdown 图片剥离与安全指令
 *   loop_dispatch.c    — 并行/串行工具调度、policy 评估、去重
 *   loop_convergence.c — 预算收敛调用、部分文本持久化、终态通知、主循环
 *
 * 本头仅在同一目录内使用，不对外暴露。
 */
#pragma once
#include "csilk/csilk.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/error.h"
#include "services/ai/runtime/limits.h"
#include "services/ai/trace/trace.h"
#include "services/ai/model/cmodel_chat.h"
#include "services/ai/tools/mcp/mcp_bridge.h"
#include "services/ai/ai_service.h"
#include "common/db.h"
#include <stdbool.h>
#include <stdint.h>
#include <pthread.h>
#include <stdlib.h>

/* -------------------------------------------------------------------------- */
/* 常量与流式桥接                                                              */
/* -------------------------------------------------------------------------- */

/** 单次运行内同参工具调用的去重槽位上限 */
#define LOOP_DUP_CALL_SLOTS 256
/** 进入模型上下文的单条工具结果字节上限（超出仅保留前缀预览） */
#define LOOP_TOOL_RESULT_MAX_BYTES 24576
/** 单次模型 HTTP 调用总超时（含流式接收全程，默认 5 分钟） */
#define LOOP_AI_HTTP_TIMEOUT_MS 300000

typedef struct {
    const ai_runtime_callbacks_t* cbs;
    void*                         user_data;
    volatile bool*                cancel_token;
    char*                         accumulated;
    size_t                        accumulated_len;
    size_t                        accumulated_cap;
    char*                         thinking_accumulated;
    size_t                        thinking_accumulated_len;
    size_t                        thinking_accumulated_cap;
} loop_stream_bridge_t;

/* -------------------------------------------------------------------------- */
/* 环境 struct（loop_env.c 定义，各模块共享）                                   */
/* -------------------------------------------------------------------------- */

typedef struct {
    ai_config_t*           cfg;
    ai_provider_t*         prov;
    const char*            model;
    bool                   is_openai_driver;
    bool                   is_responses_driver;
    double                 eff_price_in;
    double                 eff_price_cached_in;
    double                 eff_price_out;
    char                   prompt_cache_key[128];
    char                   active_response_id[128];
    size_t                 chained_msg_idx;
    csilk_ai_t*            ai_inst;
    ai_cmodel_client_t*    cmodel_client;
    const csilk_ai_tool_t* tools;
    size_t                 tool_count;
    const csilk_ai_tool_t* merged_tools;
    size_t                 merged_tool_count;
    csilk_ai_tool_t*       routed_tools;
    csilk_ai_tool_t*       coding_merged_tools;
    csilk_ai_tool_t*       local_mcp_tools;
    size_t                 local_mcp_tool_count;
    int                    mcp_merged;
    csilk_ai_message_t*    msgs;
    size_t                 mc;
    size_t                 initial_mc;
    char*                  owner_sys_prompt;
    ai_trace_t*            trace;
    int                    auto_created_trace;
    int                    http_timeout_ms;
} loop_exec_env_t;

/* -------------------------------------------------------------------------- */
/* 并行任务 struct（loop_dispatch.c 使用）                                      */
/* -------------------------------------------------------------------------- */

typedef struct {
    size_t               call_idx;
    int64_t              user_id;
    int64_t              session_id;
    char                 tool_call_id[128];
    char*                tool_name;
    char*                raw_arguments;
    csilk_json_t*        args;
    const volatile bool* cancel_token;
    const csilk_json_t*  metadata;
    char                 workspace_root[4096];
    const char*          extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t               extra_writable_dir_count;
    ai_sandbox_mode_t    sandbox_mode;
    ai_approval_policy_t approval_policy;
    char                 runner_id[64];
    char                 provider_id[64];
    char                 model_name[128];
    bool                 enable_web_search;
    int                  subagent_depth;
    int                  subagent_max_depth;
    char                 subagent_id[32];
    const csilk_json_t*  parent_messages;
    const ai_runtime_callbacks_t* cbs;
    void*                cb_udata;
    char*                result_str;
    long                 span_ms;
    bool                 executed;
    bool                 success;
} ai_parallel_task_t;

/* -------------------------------------------------------------------------- */
/* loop_env.c 导出                                                            */
/* -------------------------------------------------------------------------- */

ai_runtime_status_t loop_prepare_env(ai_runtime_context_t*         ctx,
                                     const ai_runtime_callbacks_t* cbs,
                                     void*                         user_data,
                                     loop_exec_env_t*              env);

void loop_cleanup_env(loop_exec_env_t* env);

void loop_persist_assistant_message(csilk_db_pool_t*              pool,
                                    int64_t                       session_id,
                                    const char*                   model,
                                    const char*                   content,
                                    const char*                   thinking,
                                    csilk_json_t*                 tc_record,
                                    const char*                   memory_refs_json,
                                    const ai_runtime_callbacks_t* cbs,
                                    void*                         user_data);

void loop_finalize_trace(ai_trace_t*               trace,
                         int                       auto_created_trace,
                         csilk_db_pool_t*          pool,
                         double                    eff_price_in,
                         double                    eff_price_out,
                         int64_t                   prompt_tokens,
                         int64_t                   completion_tokens,
                         const ai_runtime_stats_t* stats,
                         ai_runtime_status_t*      status);

void loop_notify_final_status(const ai_runtime_status_t*    status,
                              const ai_runtime_stats_t*     stats,
                              const ai_runtime_callbacks_t* cbs,
                              void*                         user_data);

/* -------------------------------------------------------------------------- */
/* loop_dispatch.c 导出                                                       */
/* -------------------------------------------------------------------------- */

/* 工具结果裁剪（UTF-8 边界安全 + JSON 合法） */
char* loop_clamp_tool_result_export(const char* result);

size_t loop_append_assistant_tool_message(csilk_ai_message_t**  msgs_ptr,
                                          size_t*               mc_ptr,
                                          const char*           content,
                                          csilk_ai_tool_call_t* tool_calls,
                                          size_t                tool_call_count);

void loop_dispatch_parallel_tools(ai_runtime_context_t*         ctx,
                                  csilk_ai_tool_call_t*         tool_calls,
                                  size_t                        n_calls,
                                  ai_trace_t*                   trace,
                                  const ai_runtime_callbacks_t* cbs,
                                  void*                         user_data,
                                  csilk_json_t*                 tc_record,
                                  uint64_t*                     seen_hashes,
                                  size_t*                       seen_count,
                                  csilk_ai_message_t**          msgs_ptr,
                                  size_t*                       mc_ptr);

void loop_dispatch_sequential_tools(csilk_db_pool_t*              pool,
                                    ai_runtime_context_t*         ctx,
                                    csilk_ai_tool_call_t*         tool_calls,
                                    size_t                        n_calls,
                                    ai_trace_t*                   trace,
                                    const ai_runtime_callbacks_t* cbs,
                                    void*                         user_data,
                                    csilk_json_t*                 tc_record,
                                    uint64_t*                     seen_hashes,
                                    size_t*                       seen_count,
                                    csilk_ai_message_t**          msgs_ptr,
                                    size_t*                       mc_ptr);

void loop_dispatch_mixed_tools(csilk_db_pool_t*              pool,
                               ai_runtime_context_t*         ctx,
                               csilk_ai_tool_call_t*         tool_calls,
                               size_t                        n_calls,
                               ai_trace_t*                   trace,
                               const ai_runtime_callbacks_t* cbs,
                               void*                         user_data,
                               csilk_json_t*                 tc_record,
                               uint64_t*                     seen_hashes,
                               size_t*                       seen_count,
                               csilk_ai_message_t**          msgs_ptr,
                               size_t*                       mc_ptr);

/* -------------------------------------------------------------------------- */
/* loop_convergence.c 导出                                                    */
/* -------------------------------------------------------------------------- */

int loop_effective_max_tokens(bool is_openai_driver, int requested_max_tokens);

bool loop_execute_budget_wrap(csilk_db_pool_t*              pool,
                              ai_runtime_context_t*         ctx,
                              loop_exec_env_t*              env,
                              csilk_ai_t*                   ai_inst,
                              const char*                   model,
                              bool                          is_openai_driver,
                              csilk_ai_message_t**          msgs_pptr,
                              size_t*                       mc_ptr,
                              int                           http_timeout_ms,
                              double                        eff_price_in,
                              double                        eff_price_out,
                              const char*                   limit_reason,
                              loop_stream_bridge_t*         bridge,
                              csilk_json_t*                 tc_record,
                              const ai_runtime_callbacks_t* cbs,
                              void*                         user_data,
                              ai_runtime_status_t*          status);

/* -------------------------------------------------------------------------- */
/* 流式桥接回调（loop_env.c 实现，主循环调用）                                   */
/* -------------------------------------------------------------------------- */

void loop_stream_on_text_chunk(const char* chunk, void* user_data);

void loop_stream_on_thinking_chunk(const char* chunk, void* user_data);

/* -------------------------------------------------------------------------- */
/* loop_retry.c 导出                                                          */
/* -------------------------------------------------------------------------- */

bool loop_is_cancelled(volatile bool* cancel_token);
bool loop_is_timeout_error_msg(const char* emsg);
int  loop_effective_max_retries(const ai_runtime_context_t* ctx);
int  loop_chat_with_retry(csilk_ai_t*                   ai_inst,
                          csilk_ai_chat_request_t*      req,
                          csilk_ai_chat_response_t*     out_res,
                          ai_cmodel_chat_ext_t*         ext,
                          ai_runtime_context_t*         ctx,
                          loop_exec_env_t*              env,
                          loop_stream_bridge_t*         bridge,
                          const ai_runtime_callbacks_t* cbs,
                          void*                         user_data,
                          csilk_ai_message_t**          msgs_pptr,
                          size_t*                       mc_ptr,
                          bool                          allow_overflow_compact,
                          int                           max_retries);

/* -------------------------------------------------------------------------- */
/* loop_dispatch.c 共享去重/缓存失效辅助（供 loop_dispatch_seq.c 使用）        */
/* -------------------------------------------------------------------------- */

uint64_t loop_dispatch_call_hash(const char* name, const char* args);
bool     loop_dispatch_is_stateful_orchestration_tool(const char* name);
bool     loop_dispatch_is_mutating_cache_invalidator(const char* name);
int      loop_dispatch_call_seen(const uint64_t* hashes, size_t count, uint64_t h);

/* -------------------------------------------------------------------------- */
/* loop_env_setup.c 导出（供 loop_prepare_env 调用）                           */
/* -------------------------------------------------------------------------- */

void loop_env_resolve_tools(const ai_runtime_context_t* ctx, loop_exec_env_t* env);
int  loop_env_build_messages(const ai_runtime_context_t* ctx, loop_exec_env_t* env);

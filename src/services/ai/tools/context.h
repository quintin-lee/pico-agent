#pragma once
#include "csilk/csilk.h"
#include "services/ai/coding/coding_types.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @struct ai_tool_context_t
 * @brief AI 工具执行上下文环境
 *
 * 封装工具执行所需的环境变量，避免工具直接依赖 HTTP 请求。
 */
typedef struct {
    csilk_db_pool_t*     pool;            /**< 数据库连接池指针 */
    int64_t              user_id;         /**< 当前操作用户 ID */
    int64_t              session_id;      /**< 当前 AI 对话会话 ID */
    char                 trace_id[64];    /**< 当前请求链路追踪 ID */
    uint32_t             permissions;     /**< 用户权限位图 */
    char                 locale[16];      /**< 用户语言区域 (如 "zh-CN") */
    char                 timezone[32];    /**< 用户时区 (如 "Asia/Shanghai") */
    csilk_json_t*        metadata;        /**< 扩展元数据键值对 */
    const volatile bool* cancel_token;    /**< 协作式取消标志（NULL 表示未接入取消） */
    bool                 forbid_internal; /**< 禁止从模型/外部运行时调用 internal_only 工具 */
    /* Coding workspace & sandbox context */
    char                 workspace_root[4096];
    char*                extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t               extra_writable_dir_count;
    ai_sandbox_mode_t    sandbox_mode;
    ai_approval_policy_t approval_policy;
    char                 tool_call_id[128];
    char                 runner_id[64];
    char                 provider_id[64];
    char                 model_name[128];
    bool                 enable_web_search;
    int                  subagent_depth;
    int                  subagent_max_depth;
    char                 subagent_id[32];
    const csilk_json_t*  parent_messages;
    void (*on_output_chunk)(const char* call_id, const char* stream, const char* chunk, void* udata);
    void (*on_file_diff)(const char* call_id, const char* path, const char* diff_text, void* udata);
    void (*on_plan_update)(const char* call_id, const char* plan_json, void* udata);
    int (*on_user_input_request)(const char* call_id,
                                 const char* questions_json,
                                 char*       out_answers_json,
                                 size_t      answers_cap,
                                 void*       udata);
    void*                callback_udata;
} ai_tool_context_t;

/**
 * @brief 创建工具执行上下文
 */
ai_tool_context_t* ai_tool_context_create(csilk_db_pool_t* pool,
                                          int64_t          user_id,
                                          int64_t          session_id,
                                          const char*      trace_id);

/**
 * @brief 释放工具执行上下文
 */
void ai_tool_context_free(ai_tool_context_t* ctx);

#ifdef __cplusplus
}
#endif

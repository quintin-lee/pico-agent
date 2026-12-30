#pragma once
#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_types.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @struct ai_tool_context_t
 * @brief AI tool execution context environment
 *
 * Encapsulates environment variables required by tool execution so tools do not depend directly on HTTP requests.
 */
typedef struct {
    csilk_db_pool_t*     pool;            /**< database connection pool pointer */
    int64_t              user_id;         /**< current operating user ID */
    int64_t              session_id;      /**< current AI conversation session ID */
    char                 task_session_id[64]; /**< persistent session id for task ledger */
    char                 trace_id[64];    /**< current request trace ID */
    uint32_t             permissions;     /**< user permission bitmap */
    char                 locale[16];      /**< user language locale (e.g. "en-US") */
    char                 timezone[32];    /**< user timezone (e.g. "UTC") */
    csilk_json_t*        metadata;        /**< extended metadata key-value pairs */
    const volatile bool* cancel_token;    /**< cooperative cancellation flag (NULL means cancellation not wired) */
    bool                 forbid_internal; /**< forbid calling internal_only tools from the model/external runtime */
    /* Coding workspace & sandbox context */
    char                 workspace_root[4096];
    char*                extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t               extra_writable_dir_count;
    ai_sandbox_mode_t    sandbox_mode;
    ai_approval_policy_t approval_policy;
    unsigned             execution_policy;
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
 * @brief Create a tool execution context
 */
ai_tool_context_t* ai_tool_context_create(csilk_db_pool_t* pool,
                                          int64_t          user_id,
                                          int64_t          session_id,
                                          const char*      trace_id);

/**
 * @brief Free a tool execution context
 */
void ai_tool_context_free(ai_tool_context_t* ctx);

#ifdef __cplusplus
}
#endif

#pragma once
#include "csilk/csilk.h"
#include "common/ai_config.h"
#include <stddef.h>

/**
 * @file ai_service.h
 * @brief AI LLM streaming chat, Function Calling tool invocation and workflow execution engine
 */

/**
 * @brief Initialize the AI engine core, load system/user config and register default Function Calling tool set
 * @param pool database connection pool
 */
void ai_init(csilk_db_pool_t* pool);

/**
 * @brief Release and gracefully shut down AI engine resources
 */
void ai_shutdown(void);

/**
 * @brief Handle an AI chat request (POST /api/ai/chat)
 * Supports SSE (Server-Sent Events) streaming responses and automatic multi-turn Function Calling
 * @param c HTTP context
 */
void ai_chat_handler(csilk_ctx_t* c);

#include "application/ai/config_provider.h"

/**
 * @brief Get the prebuilt csilk_ai_t instance in the current snapshot (requires ai_config_acquire first).
 *        The instance's lifetime follows the snapshot and is guaranteed valid while acquire is held.
 * @return csilk_ai_t* instance pointer or NULL (unconfigured / instance creation failed)
 */
static inline csilk_ai_t*
ai_snapshot_ai_instance(const ai_config_t* cfg)
{
    return ai_config_get_ai_instance(cfg);
}

/**
 * @brief Execute a workflow and stream an analysis report over SSE
 *
 * @param c                    HTTP context
 * @param user_id               user ID
 * @param session_id            conversation session ID
 * @param workflow_title        workflow title
 * @param structured_data_json  extracted structured data JSON string
 * @param user_prompt           display prompt for initiating the workflow (stored as ai_messages user row; may be NULL)
 * @return int                 0 streaming started successfully; -1 error
 */
int ai_service_stream_report(csilk_ctx_t* c,
                             int64_t      user_id,
                             int64_t      session_id,
                             const char*  workflow_title,
                             const char*  structured_data_json,
                             const char*  user_prompt);

/**
 * @brief Execute a workflow (extended version: supports privacy mode and external cancellation flag)
 *
 * @param req_privacy_mode request-level privacy mode override (may be NULL)
 * @param cancel_token     caller-owned cooperative cancellation flag (may be NULL); when non-NULL passed to Runtime,
 *                         stops subsequent turns once set, avoiding duplicate template report double-writes to DB
 * @return int  0 = unconfigured fallback available (no default provider/model/key; caller should fall back to template report)
 *           1 = model streaming report succeeded (caller should skip template fallback and template DB double-write)
 *          -1 = error or cancellation after streaming started (caller must not append a second template report/double-write)
 */
int ai_service_stream_report_ex(csilk_ctx_t*   c,
                                int64_t        user_id,
                                int64_t        session_id,
                                const char*    workflow_title,
                                const char*    structured_data_json,
                                const char*    user_prompt,
                                const char*    req_privacy_mode,
                                volatile bool* cancel_token);

#pragma once
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    csilk_db_pool_t* pool;
    int64_t          user_id;
    int64_t          session_id;
    csilk_json_t*    params;
    csilk_json_t*    shared_state;
    volatile bool*   cancel_token;      /* SSE disconnect / client cancel -> set; NULL = do not check */
    char             user_prompt[2048]; /* Display prompt for the user initiating a workflow (persisted to session history) */
    char             privacy_mode[32];  /* Request-level privacy redaction mode override: full / quantized / ratio_only */
} ai_wf_context_t;

/**
 * @brief Create a workflow execution context
 */
ai_wf_context_t* ai_wf_context_create(csilk_db_pool_t*    pool,
                                      int64_t             user_id,
                                      int64_t             session_id,
                                      const csilk_json_t* params);

/**
 * @brief Free a workflow execution context
 */
void ai_wf_context_free(ai_wf_context_t* ctx);

/**
 * @brief Set a shared state variable
 */
void ai_wf_context_set(ai_wf_context_t* ctx, const char* key, const char* value);

/**
 * @brief Get a shared state variable
 */
const char* ai_wf_context_get(const ai_wf_context_t* ctx, const char* key);

#ifdef __cplusplus
}
#endif

#pragma once
#include "common/ai_trace.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Create and initialize a Trace instance
 */
ai_trace_t* ai_trace_create(int64_t user_id, int64_t session_id);

/**
 * @brief Destroy a Trace instance
 */
void ai_trace_destroy(ai_trace_t* trace);

#ifdef __cplusplus
}
#endif

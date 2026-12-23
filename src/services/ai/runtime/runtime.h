#pragma once
#include "csilk/csilk.h"
#include "common/ai_config.h"
#include "services/ai/runtime/error.h"
#include "services/ai/runtime/limits.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/runtime/session.h"
#include "services/ai/memory/memory.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the AI runtime subsystem
 */
void ai_runtime_init(csilk_db_pool_t* pool);

/**
 * @brief Shut down the AI runtime subsystem
 */
void ai_runtime_shutdown(void);

#ifdef __cplusplus
}
#endif

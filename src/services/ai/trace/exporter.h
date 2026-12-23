#pragma once
#include "csilk/csilk.h"
#include "common/ai_trace.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Persist a Trace record to the database repository
 */
int ai_trace_export_to_db(csilk_db_pool_t* pool, ai_trace_t* trace);

/**
 * @brief Export a user's AI statistics summary JSON
 */
csilk_json_t* ai_trace_export_stats(csilk_db_pool_t* pool, int64_t user_id);

#ifdef __cplusplus
}
#endif

#pragma once
#include "services/ai/tools/registry.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register all general-purpose tools and time/report helper AI tools
 */
void ai_tool_report_register_all(void);

/**
 * @brief Parse an uploaded file's content into a string
 */
char* ai_tool_parse_file_to_string(
    csilk_db_pool_t* pool, const char* data, size_t data_len, const char* filename, size_t max_len);

#ifdef __cplusplus
}
#endif

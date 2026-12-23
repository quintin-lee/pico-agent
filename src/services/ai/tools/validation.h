#pragma once
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Strictly validate input arguments by type and required fields against a JSON Schema
 *
 * @param schema tool definition's JSON Schema
 * @param args input arguments object to validate
 * @param err_buf buffer receiving error info
 * @param err_sz buffer capacity
 * @return int 0 on pass, -1 on failure
 */
int ai_tool_validate_args(const csilk_json_t* schema,
                          const csilk_json_t* args,
                          char*               err_buf,
                          size_t              err_sz);

/**
 * @brief Normalize tool input arguments (trim leading/trailing whitespace, type conversion, inject defaults)
 *
 * @param schema tool definition's JSON Schema
 * @param args raw input arguments
 * @return csilk_json_t* new normalized JSON object (caller frees)
 */
csilk_json_t* ai_tool_normalize_args(const csilk_json_t* schema, const csilk_json_t* args);

#ifdef __cplusplus
}
#endif

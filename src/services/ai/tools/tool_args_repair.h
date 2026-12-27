#pragma once
#include "csilk/csilk.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Parse tool-call arguments, repairing common LLM JSON mistakes.
 *
 * Repair chain (bounded to 512 KiB input):
 *   1. direct JSON parse
 *   2. strip markdown fences / surrounding prose, extract the object span
 *   3. repair comments, trailing commas, single-quoted strings, unquoted keys,
 *      Python literals and raw newlines inside strings
 *   4. last-resort key=value / key: value line extraction
 *
 * @param raw      raw argument text emitted by the model (may be NULL)
 * @param repaired optional out flag, true when a repair step was needed
 * @return heap JSON object (caller frees) or NULL when unrecoverable
 */
csilk_json_t* ai_tool_args_parse_or_repair(const char* raw, bool* repaired);

#ifdef __cplusplus
}
#endif

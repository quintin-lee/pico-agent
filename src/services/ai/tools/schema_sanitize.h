#pragma once
#include "csilk/csilk.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Sanitize an MCP/remote tool JSON Schema for model providers.
 *
 * Inlines internal `$ref` (from `#/$defs/...`, `#/definitions/...` or any
 * JSON Pointer), drops unresolvable/external refs without discarding the rest
 * of the schema, flattens `allOf`, strips null branches from `anyOf`/`oneOf`
 * and `type` unions, drops `additionalProperties: true`, collapses/truncates
 * descriptions, removes leaked HTTP auth header properties, and strips schema
 * dialect metadata that providers do not understand.
 *
 * @return sanitized owned schema object (caller frees), never NULL except OOM;
 *         malformed/non-object input falls back to an empty object schema.
 */
csilk_json_t* ai_schema_sanitize(const csilk_json_t* schema);

/**
 * @brief Parse a raw schema JSON string and sanitize it (see ai_schema_sanitize).
 */
csilk_json_t* ai_schema_sanitize_json(const char* schema_json);

#ifdef __cplusplus
}
#endif

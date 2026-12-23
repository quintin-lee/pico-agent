#pragma once
#include "services/ai/tools/registry.h"
#include "services/ai/tools/context.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Dispatch and execute an AI tool through the full security pipeline
 *
 * Pipeline stages:
 * 1. Tool Resolver (name lookup and existence check)
 * 2. Schema Validator (JSON structure, required fields and type checks)
 * 3. Permission Check (user permission validation)
 * 4. Risk Check (risk level assessment and blocking)
 * 5. Confirmation (two-step confirmation draft mechanism for high-risk monetary actions)
 * 6. Tool Executor (business execution and atomic transaction control)
 * 7. Audit & Trace (audit logging and execution chain tracing)
 *
 * @param ctx tool execution context
 * @param tool_name tool name
 * @param raw_arguments_json raw JSON argument string output by the model
 * @return char* heap-allocated JSON result string (caller frees)
 */
char* ai_tool_dispatch(const ai_tool_context_t* ctx,
                       const char*              tool_name,
                       const char*              raw_arguments_json);

/**
 * @brief Tool dispatch entry for an already-parsed JSON argument object
 */
char* ai_tool_dispatch_parsed(const ai_tool_context_t* ctx,
                              const char*              tool_name,
                              const csilk_json_t*      args);

/**
 * @brief Check whether a tool's JSON return top-level object contains a valid error field
 */
bool ai_tool_result_is_error(const char* result_json);

#ifdef __cplusplus
}
#endif

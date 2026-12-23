#pragma once
#include "csilk/csilk.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char* id;
    char* name;
    char* arguments;
} ai_model_tool_call_t;

typedef struct {
    char*                 content;
    ai_model_tool_call_t* tool_calls;
    int                   tool_call_count;
    int                   prompt_tokens;
    int                   completion_tokens;
    int                   total_tokens;
    char*                 finish_reason;
} ai_model_response_t;

/**
 * @brief Parse the LLM's complete Chat Completion response message
 * @param json_str raw JSON response returned by the model
 * @return constructed response object (release via ai_model_response_free)
 */
ai_model_response_t* ai_model_parse_response(const char* json_str);

/**
 * @brief Free a response object
 */
void ai_model_response_free(ai_model_response_t* resp);

#ifdef __cplusplus
}
#endif

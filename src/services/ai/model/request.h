#pragma once
#include "csilk/csilk.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char*   model;
    csilk_json_t* messages;
    bool          stream;
    double        temperature;
    bool          enable_tools;
} ai_model_request_params_t;

/**
 * @brief Build an OpenAI-compatible Chat Completion request JSON object
 * @param params request parameter definition
 * @return constructed csilk_json_t* request body (caller frees)
 */
csilk_json_t* ai_model_build_request_json(const ai_model_request_params_t* params);

#ifdef __cplusplus
}
#endif

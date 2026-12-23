#pragma once
#include "common/ai_config.h"
#include "csilk/csilk.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Resolve and validate the requested model name, returning the provider's default model if invalid
 */
const char* ai_model_resolve_name(const ai_provider_t* provider,
                                  const ai_config_t*   cfg,
                                  const char*          requested_model);

/**
 * @brief Serialize the provider's supported model list as a JSON array
 */
csilk_json_t* ai_model_list_to_json(const ai_provider_t* provider);

#ifdef __cplusplus
}
#endif

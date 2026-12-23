#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AI_VISION_STRUCTURED_MAX_IMAGES          5
#define AI_VISION_STRUCTURED_MAX_TOTAL_B64_BYTES (25U * 1024U * 1024U)

/**
 * @brief Structured multimodal vision invocation request parameters (no free-form chat prompt or redaction approximation instructions attached)
 */
typedef struct {
    const char* const* image_urls;        /**< 1..5 data:image/<mime>;base64,... URLs */
    size_t             image_count;       /**< image count */
    const char*        prompt;            /**< complete structured extraction prompt */
    const char*        model_override;    /**< optional model override */
    const char*        provider_override; /**< optional provider override */
    int                max_tokens;        /**< defaults to 4096 when <=0 */
    double             temperature;       /**< defaults to 0.1 when <0 */
    int                timeout_sec;       /**< defaults to 90 when <=0 */
} ai_vision_structured_req_t;

/**
 * @brief Vision invocation Hook for offline tests only (passes already-validated request parameters)
 */
typedef int (*ai_vision_structured_hook_fn)(const ai_vision_structured_req_t* req,
                                            char**                            out_raw_text,
                                            char*                             err_buf,
                                            size_t                            err_cap);

/**
 * @brief Register/clear the structured vision invocation test Hook (NULL restores normal network calls)
 */
void ai_vision_structured_set_test_hook(ai_vision_structured_hook_fn fn);

/**
 * @brief Execute a structured vision extraction request and output the model's raw response text
 *
 * @param req          request parameters (image data URLs and prompt)
 * @param out_raw_text output heap-allocated string (caller frees), set to NULL on failure
 * @param err_buf      error message buffer
 * @param err_cap      error message buffer capacity
 * @return 0 on success, -1 on failure
 */
int ai_vision_call_structured(const ai_vision_structured_req_t* req,
                              char**                            out_raw_text,
                              char*                             err_buf,
                              size_t                            err_cap);

/**
 * @brief Strip Markdown code fences from the vision model's raw text and extract the JSON object string
 *
 * @param raw raw output text
 * @return heap-allocated JSON substring (caller frees), NULL when input is empty
 */
char* ai_vision_extract_json_block(const char* raw);

#ifdef __cplusplus
}
#endif

#pragma once

#include "common/ai_config.h"
#include "services/ai/tools/mask.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AI_VISION_MAX_IMAGES    3
#define AI_VISION_MAX_B64_BYTES (10U * 1024U * 1024U)

typedef struct {
    char        mime[32];      /* Normalized: image/png, image/jpeg, image/webp, image/gif */
    const char* b64_data;      /* Pointer inside original data_url after ";base64," */
    size_t      b64_len;
    const char* full_data_url; /* Original data_url pointer */
} ai_vision_image_t;

typedef struct {
    char* text;        /* Heap-allocated PII-masked analysis text (NULL on error) */
    char  error[256];  /* Human-readable error when text == NULL */
    int   image_count; /* Number of images processed */
} ai_vision_result_t;

/**
 * Validate and parse a `data:image/<mime>;base64,<payload>` URL.
 * Allows only image/png, image/jpeg (and image/jpg -> normalized to image/jpeg),
 * image/webp, image/gif. Rejects http/file/svg/empty/invalid base64/oversized payloads.
 * Returns 0 on success, -1 on validation error.
 */
int ai_vision_parse_data_url(const char* data_url, ai_vision_image_t* out);

/**
 * Pure request JSON builder (unit-testable without network).
 * - driver == "anthropic": Anthropic Messages API payload with
 *   `{type:"image", source:{type:"base64", media_type, data}}` + `{type:"text", text}`.
 * - driver == "openai" / "ollama": OpenAI Vision chat/completions payload with
 *   `{type:"text", text}` + `{type:"image_url", image_url:{url, detail:"auto"}}`.
 * Returns heap-allocated JSON string (caller frees) or NULL.
 */
char* ai_vision_build_request_json(const char*              driver,
                                   const char*              model,
                                   const char*              user_prompt,
                                   const ai_vision_image_t* images,
                                   int                      image_count,
                                   size_t*                  out_len);

char* ai_vision_build_request_json_ex(const char*              driver,
                                      const char*              model,
                                      const char*              user_prompt,
                                      const ai_vision_image_t* images,
                                      int                      image_count,
                                      ai_privacy_mode_t        privacy_mode,
                                      size_t*                  out_len);

char* ai_vision_build_request_json_coding(const char*              driver,
                                          const char*              model,
                                          const char*              user_prompt,
                                          const ai_vision_image_t* images,
                                          int                      image_count,
                                          size_t*                  out_len);

char* ai_vision_sanitize_output_text(const char* raw_text, ai_privacy_mode_t privacy_mode);

/**
 * Pure response text extractor (unit-testable without network).
 * - driver == "anthropic": joins `content[].text` where `type == "text"`.
 * - driver == "openai" / "ollama": extracts `choices[0].message.content` (string or parts array).
 * Returns heap-allocated string (caller frees) or NULL.
 */
char* ai_vision_extract_response_text(const char* driver, const char* resp_json);

/**
 * Execute SSRF-hardened Vision API call for 1..AI_VISION_MAX_IMAGES data URLs,
 * applying mandatory PII masking (`ai_mask_pii_text`) to the extracted text.
 * Returns 0 on success (out_res->text non-NULL), -1 on failure (out_res->error populated).
 */
int ai_vision_analyze_images(const ai_provider_t* prov,
                             const char*          model,
                             const char*          user_prompt,
                             const char* const*   data_urls,
                             int                  image_count,
                             ai_privacy_mode_t    privacy_mode,
                             ai_vision_result_t*  out_res);

int ai_vision_analyze_images_ex(const ai_provider_t* prov,
                                const char*          model,
                                const char*          user_prompt,
                                const char* const*   data_urls,
                                int                  image_count,
                                ai_privacy_mode_t    privacy_mode,
                                bool                 coding_mode,
                                ai_vision_result_t*  out_res);

void ai_vision_result_free(ai_vision_result_t* res);

#ifdef __cplusplus
}
#endif

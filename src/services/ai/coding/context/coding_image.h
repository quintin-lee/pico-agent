#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Read an image file (PNG/JPEG/GIF/WEBP, max 6MB) and encode as data URL.
 */
int coding_image_encode_data_url(const char* abs_path,
                                 char**      out_data_url,
                                 char*       err_buf,
                                 size_t      err_cap);

/**
 * @brief Analyze 1..AI_VISION_MAX_IMAGES local image files using the active Vision provider.
 */
int coding_image_analyze_files(const char* const* abs_paths,
                               size_t             count,
                               const char*        prompt,
                               const char*        provider_id,
                               const char*        model_name,
                               char**             out_text,
                               char*              err_buf,
                               size_t             err_cap);

#ifdef __cplusplus
}
#endif

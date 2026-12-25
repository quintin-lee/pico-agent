#pragma once

#include "services/ai/model/vision.h"
#include <stdbool.h>
#include <stddef.h>

char* ai_vision_priv_build_request_json_internal(const char*              driver,
                                                 const char*              model,
                                                 const char*              user_prompt,
                                                 const ai_vision_image_t* images,
                                                 int                      image_count,
                                                 ai_privacy_mode_t        privacy_mode,
                                                 bool                     coding_mode,
                                                 size_t*                  out_len);

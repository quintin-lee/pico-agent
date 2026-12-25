#pragma once

#include "services/ai/tools/mask.h"
#include "csilk/csilk.h"
#include <stdbool.h>

csilk_json_t* mask_priv_mask_node(const csilk_json_t* v,
                                  const char*         key,
                                  ai_privacy_mode_t   mode,
                                  bool*               changed);

#pragma once

#include "cli/config/coding_config.h"
#include "csilk/csilk.h"

#include <stdbool.h>

void coding_config_layer_priv_apply_fields(const csilk_json_t*   obj,
                                           pico_coding_config_t* cfg,
                                           bool                  restricted,
                                           pico_cfg_origin_t     origin);

void coding_config_layer_priv_apply_sections(const csilk_json_t*   obj,
                                             pico_coding_config_t* cfg,
                                             bool                  restricted,
                                             bool                  ignore_rules,
                                             pico_cfg_origin_t     origin);

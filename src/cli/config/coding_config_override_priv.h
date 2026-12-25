#pragma once

#include "cli/config/coding_config.h"

int coding_config_override_priv_apply_ext(pico_coding_config_t* cfg,
                                          const char*           key,
                                          const char*           val);

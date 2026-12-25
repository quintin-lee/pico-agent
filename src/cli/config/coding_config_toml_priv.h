#pragma once

#include "csilk/csilk.h"

#include <stdbool.h>
#include <stddef.h>

void          coding_config_toml_priv_skip_ws(const char** pp);
bool          coding_config_toml_priv_parse_key_segment(const char** pp, char* out, size_t cap);
csilk_json_t* coding_config_toml_priv_ensure_child_object(csilk_json_t* parent, const char* key);
void          coding_config_toml_priv_set_object_value(csilk_json_t* obj,
                                                         const char*   key,
                                                         csilk_json_t* val);
csilk_json_t* coding_config_toml_priv_parse_value(const char** pp, int depth);

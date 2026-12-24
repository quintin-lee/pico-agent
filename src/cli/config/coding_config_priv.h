#pragma once

#include "cli/config/coding_config.h"
#include "csilk/csilk.h"

#include <stdbool.h>
#include <stddef.h>

bool          pico_cfg_get_pico_home(char* out, size_t cap);
csilk_json_t* pico_cfg_read_json_file(const char* path);
int           pico_cfg_ensure_dir_recursive(const char* path);
int           pico_cfg_write_json_file_atomic(const char* path, const csilk_json_t* obj);
void          pico_cfg_canonicalize_ws(const char* workspace_root, char* out, size_t cap);
void          pico_cfg_add_extra_dir_unique(pico_coding_config_t* cfg, const char* dir);
const char*   pico_cfg_lookup_trust_in_doc(const csilk_json_t* doc, const char* ws_canon);
void          pico_cfg_apply_extra_layer(const csilk_json_t* obj, pico_coding_config_t* cfg, bool restricted);
void          pico_coding_config_apply_otel(const pico_coding_config_t* cfg);

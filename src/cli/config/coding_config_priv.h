#pragma once

#include "cli/config/coding_config.h"
#include "csilk/csilk.h"

#include <stdbool.h>
#include <stddef.h>

bool          pico_cfg_is_known_config_key(const char* key);
bool          pico_cfg_get_pico_home(char* out, size_t cap);
csilk_json_t* pico_cfg_read_json_file(const char* path);
int           pico_cfg_ensure_dir_recursive(const char* path);
int           pico_cfg_write_json_file_atomic(const char* path, const csilk_json_t* obj);
void          pico_cfg_canonicalize_ws(const char* workspace_root, char* out, size_t cap);
void          pico_cfg_add_extra_dir_unique(pico_coding_config_t* cfg, const char* dir);
void          pico_cfg_load_rules_dir(pico_coding_config_t* cfg, const char* dir_path, bool restricted);
void          pico_cfg_apply_exec_rule(pico_coding_config_t* cfg, const char* prefix, ai_exec_rule_action_t action, const char* justification, bool restricted);
ai_exec_rule_action_t pico_cfg_parse_rule_action(const char* s);
void          pico_cfg_add_or_replace_rule(pico_coding_config_t* cfg, const char* prefix, ai_exec_rule_action_t action, const char* justification);
const char*   pico_cfg_lookup_trust_in_doc(const csilk_json_t* doc, const char* ws_canon);
void          pico_cfg_apply_extra_layer(const csilk_json_t* obj, pico_coding_config_t* cfg, bool restricted);
void          pico_cfg_apply_lsp_json(pico_coding_config_t* cfg, const csilk_json_t* lsp_obj, bool restricted);
void          pico_coding_config_apply_otel(const pico_coding_config_t* cfg);

/* coding_config_layer.c */
int  pico_cfg_validate_config_layer_strict(const csilk_json_t* obj,
                                          const char*          src_path,
                                          char*               err_buf,
                                          size_t               err_cap);
void pico_cfg_record_active_layer(pico_coding_config_t* cfg, const char* type, const char* path);
void pico_cfg_apply_json_layer(const csilk_json_t*   obj,
                               pico_coding_config_t* cfg,
                               bool                  restricted,
                               bool                  ignore_rules,
                               pico_cfg_origin_t     origin);

/* coding_config_runtime.c */
bool pico_cfg_validate_auto_continue_json(const csilk_json_t* v);
bool pico_cfg_validate_max_segments_json(const csilk_json_t* v);
bool pico_cfg_validate_task_timeout_sec_json(const csilk_json_t* v);
bool pico_cfg_validate_task_token_budget_json(const csilk_json_t* v);
bool pico_cfg_validate_task_cost_budget_usd_json(const csilk_json_t* v);
bool pico_cfg_parse_auto_continue_str(const char* s, bool* out);
bool pico_cfg_parse_max_segments_str(const char* s, int* out);
bool pico_cfg_parse_task_timeout_sec_str(const char* s, int* out);
bool pico_cfg_parse_task_token_budget_str(const char* s, int* out);
bool pico_cfg_parse_image_budget_str(const char* s, size_t* out);
bool pico_cfg_parse_task_cost_budget_usd_str(const char* s, double* out);

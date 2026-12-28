#pragma once

#include "cli/config/coding_config.h"
#include "csilk/csilk.h"
#include "services/ai/runtime/context.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool   auto_continue;
    int    max_segments;
    int    task_timeout_sec;
    int    task_token_budget;
    double task_cost_budget_usd;
    size_t max_history_images;   /* outbound image budget: high-water count (0 = unlimited) */
    size_t max_history_image_mb; /* outbound image budget: high-water decoded MB (0 = unlimited) */
} pico_task_limits_cfg_t;

pico_task_limits_cfg_t pico_coding_config_extract_task_limits(const pico_coding_config_t* cfg);
void pico_coding_config_apply_task_limits(ai_runtime_context_t*         rctx,
                                          int                           effective_max_turns,
                                          const pico_task_limits_cfg_t* task_cfg);
void pico_coding_config_apply_runtime_limits(ai_runtime_context_t*       rctx,
                                             int                         effective_max_turns,
                                             const pico_coding_config_t* cfg);
int     pico_coding_effective_max_segments(const pico_coding_config_t* cfg);
int     pico_coding_task_effective_max_segments(const pico_task_limits_cfg_t* task_cfg);
int64_t pico_coding_task_timeout_ms(int task_timeout_sec);
int     pico_coding_effective_tool_budget(int max_turns, bool auto_continue, int max_segments);

/* Shared JSON validators for auto-continuation keys. */
bool pico_cfg_validate_auto_continue_json(const csilk_json_t* v);
bool pico_cfg_validate_max_segments_json(const csilk_json_t* v);
bool pico_cfg_validate_task_timeout_sec_json(const csilk_json_t* v);
bool pico_cfg_validate_task_token_budget_json(const csilk_json_t* v);
bool pico_cfg_validate_task_cost_budget_usd_json(const csilk_json_t* v);
bool pico_cfg_parse_image_budget_str(const char* s, size_t* out);

/* Shared strict full-string parsers for auto-continuation keys. */
bool pico_cfg_parse_auto_continue_str(const char* s, bool* out);
bool pico_cfg_parse_max_segments_str(const char* s, int* out);
bool pico_cfg_parse_task_timeout_sec_str(const char* s, int* out);
bool pico_cfg_parse_task_token_budget_str(const char* s, int* out);
bool pico_cfg_parse_task_cost_budget_usd_str(const char* s, double* out);

#ifdef __cplusplus
}
#endif

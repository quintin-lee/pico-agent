#pragma once

#include "services/ai/coding/coding_types.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char                  provider[64];
    char                  model[128];
    char                  reasoning_effort[16];
    bool                  has_sandbox;
    ai_sandbox_mode_t     sandbox;
    bool                  has_approval;
    ai_approval_policy_t  approval;
    int                   max_turns;
    int                   context_window;
    bool                  has_thinking;
    bool                  enable_thinking;
    char                  profile[64];
    char                  extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t                extra_writable_dir_count;
    ai_exec_policy_rule_t exec_rules[AI_MAX_EXEC_POLICY_RULES];
    size_t                exec_rule_count;
} pico_coding_config_t;

/**
 * @brief Load layered config from <pico_home>/config.json and
 *        <workspace_root>/.pico-agent/config.json, overlaying active profile.
 */
void pico_coding_config_load(const char*           workspace_root,
                             const char*           profile_override,
                             pico_coding_config_t* out);

/**
 * @brief Apply a single `-c key=value` override string to cfg.
 * @return 0 on success, -1 on unknown key or invalid value.
 */
int pico_coding_config_apply_override(pico_coding_config_t* cfg, const char* kv);

#ifdef __cplusplus
}
#endif

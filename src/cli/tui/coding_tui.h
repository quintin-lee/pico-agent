#pragma once

#include "cli/config/coding_config_runtime.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/model/vision.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char*          workspace_root;
    ai_sandbox_mode_t    sandbox;
    ai_approval_policy_t approval;
    const char*          provider;
    const char*          model;
    const char*          reasoning_effort;
    int                  max_turns;
    pico_task_limits_cfg_t task_limits;
    bool                 enable_thinking;
    bool                 enable_web_search;
    int                  auto_compact_pct; /* 0=default 80, -1=disabled, 40..95=threshold */
    bool                 enable_bell;
    bool                 enable_mouse_scroll;
    bool                 no_alt_screen;
    const char*          theme;
    bool                 history_disabled;
    const char*          notify_cmd;
    const char*          image_paths[AI_VISION_MAX_IMAGES];
    size_t               image_count;
    const char*          resume_session_id;
    bool                 continue_latest;
    bool                 open_resume_picker;
    bool                 fork_session;
    bool                 ephemeral;
    const char*          extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t               extra_writable_dir_count;
    int                  context_window;
    bool                 is_worktree;
    const char*          worktree_base_repo;
    const char*          worktree_name;
    const char*          initial_prompt;
} pico_tui_options_t;

/**
 * @brief Run the full-screen interactive ANSI/termios TUI for `pico-agent cli`.
 * @return 0 on clean exit, non-zero on error.
 */
int pico_tui_run(const pico_tui_options_t* opts);

#ifdef __cplusplus
}
#endif

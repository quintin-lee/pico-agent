#pragma once

#include "cli/tui/coding_tui_priv.h"

#include <stdbool.h>

extern bool coding_tui_slash_priv_handle_mode(tui_app_t* app, const char* line);
extern bool coding_tui_slash_priv_handle_clear(tui_app_t* app, const char* line);
extern bool coding_tui_slash_priv_handle_cwd(tui_app_t* app, const char* line);
extern bool coding_tui_slash_priv_handle_sandbox(tui_app_t* app, const char* line);
extern bool coding_tui_slash_priv_handle_approval(tui_app_t* app, const char* line);
extern bool coding_tui_slash_priv_handle_fast(tui_app_t* app, const char* line);
extern bool coding_tui_slash_priv_handle_review(tui_app_t* app, const char* line);

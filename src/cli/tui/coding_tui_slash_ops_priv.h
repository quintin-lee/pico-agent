#pragma once

#include "cli/tui/coding_tui_priv.h"

#include <stdbool.h>

extern bool coding_tui_slash_ops_priv_handle_ui(tui_app_t* app, const char* line);
extern bool coding_tui_slash_ops_priv_handle_session(tui_app_t* app, const char* line);

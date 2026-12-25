#pragma once

#include "cli/tui/coding_tui_priv.h"

#include <stdbool.h>
#include <stddef.h>

bool   coding_tui_markdown_priv_is_table_sep_line(const char* s, size_t len);
size_t coding_tui_markdown_priv_render_table(vlines_t*          vl,
                                             const char*        start,
                                             int                max_cols,
                                             const tui_theme_t* th);

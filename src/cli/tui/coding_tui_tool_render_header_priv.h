#pragma once

/**
 * @file coding_tui_tool_render_header_priv.h
 * @brief Internal helpers for the tool-entry header line (icon · verb · args).
 *
 * Split out of coding_tui_tool_render.c so the transcript module stays under
 * the size threshold: this unit renders the single header line, while the
 * public unit appends the folded/expanded output preview below it.
 */

#include "cli/tui/coding_tui_priv.h"

/**
 * Render one tool entry's header line (spinner/done icon, verb, args badge and
 * inline summary) into @p vl, honoring @p cols and the @p expand fallback.
 */
void tui_tool_render_header(const tui_app_t*   app,
                            vlines_t*          vl,
                            const tui_entry_t* e,
                            int                cols,
                            bool               expand,
                            const tui_theme_t* th);

/** Count newlines in @p s (last unterminated line counts once). */
int tui_tool_render_count_lines(const char* s, size_t len);
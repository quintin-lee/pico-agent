#pragma once

#include "cli/tui/coding_tui_theme.h"

#include <stdbool.h>
#include <stddef.h>

/* Rendered mermaid result. Each line is ANSI-styled and already indented by
 * two spaces so callers can hand ownership directly to vl_push_owned(). */
typedef struct {
    char** lines;
    size_t count;
    char   type[24];
} tui_mermaid_result_t;

/* Attempt to render source as a Unicode diagram. complete=false indicates the
 * fence is still streaming; failures return false so the caller can show the
 * original code block. On success, out owns lines until result_free(). */
bool tui_mermaid_render(const char*       src,
                        size_t            len,
                        int               max_cols,
                        const tui_theme_t* th,
                        bool              complete,
                        tui_mermaid_result_t* out);

void tui_mermaid_result_free(tui_mermaid_result_t* r);

/* coding_tui_banner_priv.h — internal helpers for the TUI welcome banner logo. */
#ifndef CODING_TUI_BANNER_PRIV_H
#define CODING_TUI_BANNER_PRIV_H

#include "cli/tui/coding_tui_priv.h"

typedef struct {
    const char* model;
    const char* dir;
    const char* mode;
    const char* mode_compact;
    const char* perm;
    const char* tips;
} tui_banner_info_t;

/* Shortens a leading $HOME prefix to "~" for compact banner display. */
void tui_banner_shorten_home(const char* path, char* out, size_t out_cap);

/* Renders the responsive welcome banner body (Spark emblem + wordmark +
 * aligned metadata rows) inside the card frame of width `inner`. */
void tui_banner_push_body(vlines_t*                vl,
                          const tui_theme_t*       th,
                          int                      inner,
                          const tui_banner_info_t* info);

#endif /* CODING_TUI_BANNER_PRIV_H */

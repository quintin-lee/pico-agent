/* coding_tui_banner_priv.h — internal helpers for the TUI welcome banner logo. */
#ifndef CODING_TUI_BANNER_PRIV_H
#define CODING_TUI_BANNER_PRIV_H

#include "cli/tui/coding_tui_priv.h"

/* Renders the ASCII wordmark + spark logo inside the banner card body.
 * No-op when the inner width is too narrow to fit it. */
void tui_banner_push_logo(vlines_t* vl, const tui_theme_t* th, int inner);

#endif /* CODING_TUI_BANNER_PRIV_H */
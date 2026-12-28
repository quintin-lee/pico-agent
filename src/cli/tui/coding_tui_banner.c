/**
 * @file coding_tui_banner.c
 * @brief ASCII wordmark + spark logo for the TUI welcome banner. Split out of
 *        coding_tui_markdown_cards.c to keep that unit under the size threshold.
 */
#include "cli/tui/coding_tui_banner_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ASCII wordmark shown in the welcome banner; mirrors the spark glyph of
 * web/public/favicon.svg (large 4-point star + small companion star). */
static const char* const TUI_BANNER_LOGO[] = {
    "           ✦           ",
    "   ╭╮       ╭╮         ",
    " ───╰╯─────╰╯─── ✧    ",
    "      pico-agent       ",
    " ───╮╭─────╮╭───       ",
    "   ╰╯       ╰╯         ",
    "           ✦           ",
};

void
tui_banner_push_logo(vlines_t* vl, const tui_theme_t* th, int inner)
{
    if (inner < 24) {
        return;
    }
    const size_t logo_lines = sizeof(TUI_BANNER_LOGO) / sizeof(TUI_BANNER_LOGO[0]);
    int          indent = (inner > 25) ? (inner - 25) / 2 : 0;
    for (size_t li = 0; li < logo_lines; li++) {
        const char* art = TUI_BANNER_LOGO[li];
        bool        is_wordmark = strstr(art, "pico-agent") != NULL;
        sbuf_t      ln = {0};
        sb_append(&ln, th->border);
        sb_append(&ln, "│ " ANSI_RESET);
        for (int sp = 0; sp < indent; sp++) {
            sb_append_n(&ln, " ", 1);
        }
        sb_append(&ln, is_wordmark ? th->text_bold : th->accent_bold);
        int w = sb_append_clipped(&ln, art, inner - indent);
        sb_append(&ln, ANSI_RESET);
        for (int sp = indent + w; sp < inner; sp++) {
            sb_append_n(&ln, " ", 1);
        }
        sb_append(&ln, th->border);
        sb_append(&ln, " │" ANSI_RESET);
        /* vl_push_owned takes ownership of the buffer: never sb_free() it. */
        vl_push_owned(vl, ln.data ? ln.data : strdup(""));
    }
}

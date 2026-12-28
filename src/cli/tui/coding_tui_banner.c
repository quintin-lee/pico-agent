/**
 * @file coding_tui_banner.c
 * @brief Responsive ANSI Shadow wordmark and half-block emblem for the TUI
 *        welcome banner. Adapts cleanly across terminal widths and all themes
 *        (including light and mono/NO_COLOR) with strict cell alignment.
 */
#include "cli/tui/coding_tui_banner_priv.h"
#include "cli/tui/coding_tui_banner_art.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TUI_BANNER_WIDE_MIN_INNER    72
#define TUI_BANNER_WIDE_COLS         68
#define TUI_BANNER_HALF_MIN_INNER    48
#define TUI_BANNER_HALF_COLS         45
#define TUI_BANNER_COMPACT_MIN_INNER 32

static const char*
banner_style(const char* s)
{
    return s ? s : "";
}

static void
banner_pad_spaces(sbuf_t* ln, int count)
{
    for (int i = 0; i < count; i++) {
        sb_append_n(ln, " ", 1);
    }
}

static void
banner_begin_line(sbuf_t* ln, const tui_theme_t* th)
{
    sb_append(ln, banner_style(th->border));
    sb_append(ln, "│ " ANSI_RESET);
}

static void
banner_end_line(vlines_t* vl, sbuf_t* ln, const tui_theme_t* th)
{
    sb_append(ln, banner_style(th->border));
    sb_append(ln, " │" ANSI_RESET);
    /* vl_push_owned takes ownership of the buffer: never sb_free() it. */
    vl_push_owned(vl, ln->data ? ln->data : strdup(""));
}

static void
banner_append_styled_art(sbuf_t* ln, const char* art, const char* fg, const char* sh)
{
    const char* cur = NULL;
    size_t      i = 0;
    size_t      len = strlen(art);
    while (i < len) {
        unsigned char c = (unsigned char)art[i];
        size_t        adv = 1;
        const char*   want = "";
        if (c == 0xe2 && i + 2 < len) {
            unsigned char c1 = (unsigned char)art[i + 1];
            unsigned char c2 = (unsigned char)art[i + 2];
            adv = 3;
            if (c1 == 0x95) {
                /* Box-drawing bevel/shadow glyphs (╔╗╚╝═║). */
                want = sh;
            } else if (c1 == 0x96 && (c2 == 0x88 || c2 == 0x80 || c2 == 0x84)) {
                /* Solid & half-block face glyphs (█▀▄). */
                want = fg;
            }
        }
        if (want != cur) {
            if (cur && cur[0]) {
                sb_append(ln, ANSI_RESET);
            }
            if (want && want[0]) {
                sb_append(ln, want);
            }
            cur = want;
        }
        sb_append_n(ln, art + i, adv);
        i += adv;
    }
    if (cur && cur[0]) {
        sb_append(ln, ANSI_RESET);
    }
}

static void
banner_append_kv(sbuf_t*            ln,
                 const tui_theme_t* th,
                 const char*        key,
                 const char*        val,
                 const char*        val_style,
                 int                avail)
{
    if (avail <= 0) {
        return;
    }
    sb_append(ln, banner_style(th->muted));
    int kw = sb_append_clipped(ln, key ? key : "", avail);
    sb_append(ln, ANSI_RESET);

    int vw = 0;
    if (kw < avail && val && val[0]) {
        sb_append(ln, banner_style(val_style));
        vw = sb_append_clipped_ellipsis(ln, val, avail - kw);
        sb_append(ln, ANSI_RESET);
    }
    banner_pad_spaces(ln, avail - kw - vw);
}

static void
banner_push_tagline_rule(vlines_t* vl, const tui_theme_t* th, int inner, const char* text, int text_w)
{
    int    dl = (inner > text_w) ? (inner - text_w) / 2 : 0;
    int    dr = (inner > text_w) ? (inner - text_w - dl) : 0;
    sbuf_t ln = {0};
    banner_begin_line(&ln, th);
    sb_append(&ln, banner_style(th->border_dim));
    for (int i = 0; i < dl; i++) {
        sb_append(&ln, "─");
    }
    sb_append(&ln, ANSI_RESET);
    sb_append(&ln, banner_style(th->muted));
    sb_append(&ln, text);
    sb_append(&ln, ANSI_RESET);
    sb_append(&ln, banner_style(th->border_dim));
    for (int i = 0; i < dr; i++) {
        sb_append(&ln, "─");
    }
    sb_append(&ln, ANSI_RESET);
    banner_end_line(vl, &ln, th);
}

static void
banner_push_wordmark(vlines_t*          vl,
                     const tui_theme_t* th,
                     int                inner,
                     int                art_cols,
                     size_t             rows,
                     size_t             split_row,
                     const char* const* pico,
                     const char* const* dash,
                     const char* const* agent)
{
    int lp = (inner - art_cols) / 2;
    int rp = inner - art_cols - lp;
    for (size_t r = 0; r < rows; r++) {
        const char* p_col = banner_style((r < split_row) ? th->accent_bold : th->accent);
        const char* a_col = banner_style((r < split_row) ? th->text_bold : th->text);
        const char* d_col = banner_style(th->secondary);
        sbuf_t      ln = {0};
        banner_begin_line(&ln, th);
        banner_pad_spaces(&ln, lp);
        banner_append_styled_art(&ln, pico[r], p_col, p_col);
        banner_append_styled_art(&ln, dash[r], d_col, d_col);
        banner_append_styled_art(&ln, agent[r], a_col, a_col);
        banner_pad_spaces(&ln, rp);
        banner_end_line(vl, &ln, th);
    }
}

static void
banner_push_wide_logo(vlines_t* vl, const tui_theme_t* th, int inner)
{
    banner_push_wordmark(vl, th, inner, TUI_BANNER_WIDE_COLS, 4, 2,
                         k_block_pico, k_block_dash, k_block_agent);
    /* Embedded rule tagline (exact display width: 53). */
    banner_push_tagline_rule(vl, th, inner, " · autonomous coding agent · local sandbox & tools · ", 53);
}

static void
banner_push_half_logo(vlines_t* vl, const tui_theme_t* th, int inner)
{
    banner_push_wordmark(vl, th, inner, TUI_BANNER_HALF_COLS, 3, 2,
                         k_half_pico, k_half_dash, k_half_agent);
    /* Embedded rule tagline (exact display width: 30). */
    banner_push_tagline_rule(vl, th, inner, " coding agent · local sandbox ", 30);
}

static void
banner_push_compact_header(vlines_t* vl, const tui_theme_t* th, int inner)
{
    const char* spark = banner_style(th->accent_bold);
    const char* dot = banner_style(th->secondary);
    const char* word = banner_style(th->text_bold);
    const char* muted = banner_style(th->muted);

    sbuf_t r1 = {0};
    banner_begin_line(&r1, th);
    sb_append(&r1, "  ");
    sb_append(&r1, spark);
    sb_append(&r1, "▄█▄" ANSI_RESET "  ");
    sb_append(&r1, dot);
    sb_append(&r1, "·" ANSI_RESET "  ");
    sb_append(&r1, word);
    sb_append(&r1, "pico-agent" ANSI_RESET);
    banner_pad_spaces(&r1, inner - 20);
    banner_end_line(vl, &r1, th);

    sbuf_t r2 = {0};
    banner_begin_line(&r2, th);
    sb_append(&r2, "  ");
    sb_append(&r2, spark);
    sb_append(&r2, "▀█▀" ANSI_RESET "     ");
    sb_append(&r2, muted);
    int tw = sb_append_clipped_ellipsis(&r2, "coding agent · local sandbox", inner - 10);
    sb_append(&r2, ANSI_RESET);
    banner_pad_spaces(&r2, inner - 10 - tw);
    banner_end_line(vl, &r2, th);

    sbuf_t sep = {0};
    banner_begin_line(&sep, th);
    banner_pad_spaces(&sep, inner);
    banner_end_line(vl, &sep, th);
}

void
tui_banner_shorten_home(const char* path, char* out, size_t out_cap)
{
    if (!out || out_cap == 0) {
        return;
    }
    if (!path || !path[0]) {
        out[0] = '\0';
        return;
    }
    const char* home = getenv("HOME");
    if (home && home[0] == '/') {
        size_t hlen = strlen(home);
        while (hlen > 1 && home[hlen - 1] == '/') {
            hlen--;
        }
        if (strncmp(path, home, hlen) == 0 && (path[hlen] == '\0' || path[hlen] == '/')) {
            snprintf(out, out_cap, "~%s", path + hlen);
            return;
        }
    }
    snprintf(out, out_cap, "%s", path);
}

void
tui_banner_push_body(vlines_t*                vl,
                     const tui_theme_t*       th,
                     int                      inner,
                     const tui_banner_info_t* info)
{
    if (!vl || !th || !info || inner <= 0) {
        return;
    }
    bool wide = (inner >= TUI_BANNER_WIDE_MIN_INNER);
    if (wide) {
        banner_push_wide_logo(vl, th, inner);
    } else if (inner >= TUI_BANNER_HALF_MIN_INNER) {
        banner_push_half_logo(vl, th, inner);
    } else if (inner >= TUI_BANNER_COMPACT_MIN_INNER) {
        banner_push_compact_header(vl, th, inner);
    }

    const char* mode_txt = wide ? info->mode : (info->mode_compact ? info->mode_compact : info->mode);
    const char* keys[5] = {"model: ", "dir:   ", "mode:  ", "perm:  ", "tips:  "};
    const char* vals[5] = {info->model, info->dir, mode_txt, info->perm, info->tips};
    size_t      start_perm = wide ? 3 : 5;
    for (size_t r = 0; r < 5; r++) {
        if (wide && r == start_perm) {
            continue; /* In wide layout, approval is in mode and session is in the frame title. */
        }
        sbuf_t ln = {0};
        banner_begin_line(&ln, th);
        banner_append_kv(&ln, th, keys[r], vals[r], r == 4 ? th->muted : th->text, inner);
        banner_end_line(vl, &ln, th);
    }
}


/**
 * @file coding_tui_render_thinking.c
 * @brief Thinking-block rendering for the TUI transcript.
 *
 * Renders each ENTRY_THINKING entry as a styled "Thinking" header line plus a
 * collapsed one-line preview when outputs are folded (Ctrl+O toggles), or the
 * full wrapped body when expanded. The header carries a live "streaming"
 * marker while the active thinking entry is still receiving chunks, and a
 * char count so long folds stay scannable.
 */

#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_theme.h"

#include <stdlib.h>
#include <string.h>

/* Display-width budget for the single-line preview; the body is rewrapped to
 * the real column width at render time, the preview only needs a cut. The
 * actual budget is the smaller of this and the live terminal column width
 * minus the prefix, so long thinking never hard-wraps in the terminal. */
#define THINK_PREVIEW_MAX_COLS 200
#define THINK_PREVIEW_PREFIX_COLS 4

static bool
tui_thinking_is_active(const tui_app_t* app, size_t idx)
{
    return app->has_active_think && app->active_think_idx == idx && app->turn_running;
}

/* Cut a display-width-bounded single-line preview (no newline) out of raw
 * text, trimming at UTF-8 character boundaries. */
static void
tui_thinking_preview(const char* text, size_t len, int max_cols, char* buf, size_t cap)
{
    size_t off = 0;
    int    w   = 0;
    while (off < len) {
        int    cw = 0;
        size_t next = utf8_next_char(text, len, off, &cw);
        if (next <= off) {
            break;
        }
        if (w > 0 && w + cw > max_cols) {
            break;
        }
        w += cw;
        off = next;
        const char c = text[off - 1];
        if (c == '\n' || c == '\r') {
            off--;
            break;
        }
    }
    /* Trim trailing whitespace so the "…" marker reads clean. */
    while (off > 0 && (text[off - 1] == ' ' || text[off - 1] == '\t')) {
        off--;
    }
    size_t n = off < cap - 1 ? off : cap - 1;
    memcpy(buf, text, n);
    buf[n] = '\0';
}

void
tui_render_thinking_block(vlines_t*     vl,
                          tui_entry_t*  e,
                          const tui_app_t* app,
                          size_t        idx,
                          int          cols,
                          bool         expand,
                          const tui_theme_t* th)
{
    const char* raw = e->text.data ? e->text.data : "";
    if (raw[0] == '\0') {
        return;
    }
    sbuf_t san = {0};
    tui_sanitize_plain(raw, strlen(raw), &san, true);
    const char* src = san.data ? san.data : "";
    size_t       src_len = san.len;
    if (src[0] == '\0') {
        sb_free(&san);
        return;
    }

    /* Header line: "⌘ Thinking · N chars" (+ streaming marker when live). */
    bool active = tui_thinking_is_active(app, idx);
    sbuf_t hl = {0};
    size_t chars = tui_count_utf8_chars(src, src_len);
    sb_printf(&hl, "%s⌘ Thinking · %zu chars%s", th->muted, chars, ANSI_RESET);
    if (active) {
        sb_append(&hl, ANSI_DIM "⋯" ANSI_RESET);
    }
    vl_push_owned(vl, hl.data ? hl.data : strdup(""));
    hl.data = NULL; /* owned by vl now */
    sb_free(&hl); /* frees NULL, resets struct */


    if (expand) {
        /* Expanded: full wrapped body under a continuation gutter. */
        vl_push_wrapped_cont(vl, "  ⌘ ", "     ", th->muted, src, cols);
    } else {
        /* Folded: one muted preview line + fold hint when truncated.
         * Budget to the real terminal width minus the prefix so the line
         * never hard-wraps (hard wraps break selection/copy geometry). */
        int budget = cols - THINK_PREVIEW_PREFIX_COLS;
        if (budget > THINK_PREVIEW_MAX_COLS) {
            budget = THINK_PREVIEW_MAX_COLS;
        }
        if (budget < 1) {
            budget = 1;
        }
        char* preview = (char*)malloc((size_t)budget + 1);
        if (!preview) {
            sb_free(&san);
            return;
        }
        tui_thinking_preview(src, src_len, budget, preview, (size_t)budget + 1);
        bool truncated = strlen(preview) < src_len;
        sbuf_t pl = {0};
        sb_printf(&pl, "%s  ⌘ %s%s", th->muted, preview, truncated ? " …" : "");
        sb_append(&pl, ANSI_RESET);
        vl_push_owned(vl, pl.data ? pl.data : strdup(""));
        pl.data = NULL; /* owned by vl now */
        sb_free(&pl);
        free(preview);
    }
    sb_free(&san);
}

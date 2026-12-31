/**
 * @file coding_tui_render_thinking.c
 * @brief Thinking-block rendering for the TUI transcript.
 *
 * Renders each ENTRY_THINKING entry as the full dim wrapped body under a
 * shared "◆ Reasoning" header (the header itself is emitted by the caller in
 * coding_tui_render_views.c) while thinking is visible, or as a collapsed
 * one-line preview when folded. Ctrl+T hides/shows reasoning entirely. A live
 * streaming marker tracks the active thinking entry, and the fold preview
 * carries a char count so long folds stay scannable.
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

    bool active = tui_thinking_is_active(app, idx);

    if (expand) {
        /* Expanded: full dim body under the shared reasoning gutter; a live
         * tail marker tracks the still-streaming block. */
        vl_push_wrapped_cont(vl, "  ⌘ ", "     ", th->muted, src, cols);
        if (active) {
            sbuf_t tail = {0};
            sb_printf(&tail, "%s%s⋯%s", th->muted, ANSI_DIM, ANSI_RESET);
            vl_push_owned(vl, tail.data ? tail.data : strdup(""));
            tail.data = NULL; /* owned by vl now; sb_free must not double-free it */
            sb_free(&tail);
        }
        sb_free(&san);
        return;
    }

    /* Folded: one dim preview line with a char-count badge, plus a fold hint
     * when truncated. Budget to the real terminal width minus the prefix so
     * the line never hard-wraps (hard wraps break selection/copy geometry). */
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
    size_t chars   = tui_count_utf8_chars(src, src_len);
    sbuf_t pl = {0};
    if (active) {
        sb_printf(&pl,
                  "%s  ⌘ %s%s%s  ·  %zu chars%s",
                  th->muted,
                  ANSI_DIM,
                  preview,
                  truncated ? " …" : "",
                  chars,
                  ANSI_RESET);
    } else {
        sb_printf(&pl,
                  "%s  ⌘ %s%s  ·  %zu chars%s",
                  th->muted,
                  preview,
                  truncated ? " …" : "",
                  chars,
                  ANSI_RESET);
    }
    vl_push_owned(vl, pl.data ? pl.data : strdup(""));
    pl.data = NULL; /* owned by vl now */
    sb_free(&pl);
    free(preview);
    sb_free(&san);
}
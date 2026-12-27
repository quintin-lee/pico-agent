#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_render_priv.h"

#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define COMP_MAX_LINES 128

/* Expand tabs exactly like sb_append_clipped does so display columns align. */
static void
comp_clip_text(sbuf_t* dst, const char* text, size_t len, int max_cols)
{
    size_t pos = 0;
    int    col = 0;
    while (pos < len && col < max_cols) {
        unsigned char c = (unsigned char)text[pos];
        if (c == '\t') {
            int take = (max_cols - col < 4) ? (max_cols - col) : 4;
            if (take <= 0) {
                break;
            }
            for (int k = 0; k < take; k++) {
                sb_append_n(dst, " ", 1);
            }
            col += take;
            pos++;
            continue;
        }
        if (c < 0x20 || c == 0x7f) {
            pos++;
            continue;
        }
        int cw = 0;
        size_t next = utf8_next_char(text, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        if (col + cw > max_cols) {
            break;
        }
        sb_append_n(dst, text + pos, next - pos);
        col += cw;
        pos = next;
    }
}

void
tui_sel_comp_snapshot_locked(tui_app_t*                          app,
                             int                                 comp_first_row,
                             int                                 pfx_w,
                             int                                 comp_avail,
                             const coding_tui_render_comp_line_t* clines,
                             int                                 total_clines,
                             int                                 vis_clines,
                             int                                 comp_scroll)
{
    app->comp_first_row = comp_first_row;
    app->comp_pfx_w = pfx_w;
    app->comp_avail = comp_avail;
    app->comp_total_clines = total_clines;
    app->comp_vis_clines = vis_clines;
    app->comp_scroll = comp_scroll;
    /* NOTE: do not clear an in-progress selection here — the render loop runs
     * between mouse down/drag/up and must not wipe the drag state. Input edits
     * already clear the selection via tui_sel_clear() in the event dispatcher. */
    app->comp_buffered = false;
    /* The render-time wrap layout is only valid for the normal composer;
     * feedback/answer overlays use a different backing buffer. */
    if (pfx_w > 0 && !app->approval_pending && !app->approval_feedback_mode &&
        !app->user_input_pending && !app->ui_custom_mode) {
        app->comp_buffered = true;
    }
    for (int i = 0; i < COMP_MAX_LINES; i++) {
        if (app->comp_buffered && i < total_clines && i < COMP_MAX_LINES) {
            app->comp_line_start[i] = clines[i].start;
            app->comp_line_end[i] = clines[i].end;
        } else {
            app->comp_line_start[i] = 0;
            app->comp_line_end[i] = 0;
        }
    }
}

/* Map a 0-based composer display row to its buffer line index (-1 = no text). */
static int
comp_map_row_locked(const tui_app_t* app, int crow)
{
    if (app->comp_vis_clines <= 0 || crow < 0) {
        return -1;
    }
    int r = crow > app->comp_vis_clines - 1 ? app->comp_vis_clines - 1 : crow;
    int li = app->comp_scroll + r;
    if (li < 0 || li >= app->comp_total_clines) {
        return -1;
    }
    return li;
}

/* Render one composer display row with the active composer selection highlighted. */
void
tui_sel_comp_render_line(sbuf_t*            frame,
                         const tui_app_t*                     app,
                         const tui_theme_t*                   th,
                         int                                  disp_row,
                         int                                  is_first,
                         const char*                          prompt_pfx,
                         int                                  pfx_w,
                         int                                  comp_avail_arg,
                         const char*                          comp_text,
                         size_t                               comp_len,
                         bool                                 show_placeholder)
{
    int comp_avail = comp_avail_arg > 0 ? comp_avail_arg : 1;
    const char* pcolor = (app->approval_pending || app->user_input_pending)
                             ? th->warning
                             : (app->sandbox == AI_SANDBOX_READ_ONLY
                                    ? th->info
                                    : (app->approval == AI_APPROVAL_NEVER ? th->secondary : th->accent));
    bool        has_sel = app->sel_active && app->sel_in_composer && app->comp_buffered;
    int         sel_c0 = -1;
    int         sel_c1 = -1;

    if (is_first) {
        sb_printf(frame, ANSI_BOLD "%s", pcolor);
        sb_append_clipped(frame, prompt_pfx, pfx_w);
        sb_append(frame, ANSI_RESET);
    } else {
        for (int sp = 0; sp < pfx_w; sp++) {
            sb_append_n(frame, " ", 1);
        }
    }

    if (show_placeholder && is_first) {
        sb_append(frame, th->muted);
        sb_append_clipped(frame, "Ask anything · @file · $skill · !cmd · /help", comp_avail);
        sb_append(frame, ANSI_RESET);
        return;
    }

    int li = comp_map_row_locked(app, disp_row);
    if (li < 0 || li >= COMP_MAX_LINES || !app->comp_buffered) {
        return;
    }
    size_t start = app->comp_line_start[li];
    size_t end = app->comp_line_end[li];
    if (end > comp_len) {
        end = comp_len;
    }
    if (start > end) {
        start = end;
    }

    if (has_sel) {
        int      sl0 = app->sel_anchor_line;
        int      sc0 = app->sel_anchor_col;
        int      sl1 = app->sel_end_line;
        int      sc1 = app->sel_end_col;
        tui_sel_normalize(sl0, sc0, sl1, sc1, &sl0, &sc0, &sl1, &sc1);
        if (li >= sl0 && li <= sl1) {
            int c1_excl = (sc1 < INT_MAX) ? (sc1 + 1) : INT_MAX;
            sel_c0 = (li == sl0) ? sc0 : 0;
            sel_c1 = (li == sl1) ? c1_excl : INT_MAX;
        }
    }

    if (sel_c0 < 0) {
        sbuf_t seg = {0};
        tui_sanitize_plain(comp_text + start, end - start, &seg, false);
        if (seg.data) {
            sb_append_clipped(frame, seg.data, comp_avail);
        }
        sb_free(&seg);
        return;
    }

    /* Highlighted path: clip to a plain buffer, then apply reverse video. */
    sbuf_t seg = {0};
    tui_sanitize_plain(comp_text + start, end - start, &seg, false);
    sbuf_t plain = {0};
    comp_clip_text(&plain, seg.data ? seg.data : "", seg.len, comp_avail);
    sb_free(&seg);

    int    col = 0;
    size_t pos = 0;
    bool   in_sel = false;
    while (pos < plain.len) {
        int    cw = 0;
        size_t next = utf8_next_char(plain.data, plain.len, pos, &cw);
        if (next <= pos) {
            break;
        }
        bool want = (cw > 0) ? (col < sel_c1 && (col + cw) > sel_c0) : in_sel;
        if (want && !in_sel) {
            sb_append(frame, "\x1b[7m");
            in_sel = true;
        } else if (!want && in_sel) {
            sb_append(frame, "\x1b[27m");
            in_sel = false;
        }
        sb_append_n(frame, plain.data + pos, next - pos);
        col += cw;
        pos = next;
    }
    if (in_sel) {
        sb_append(frame, "\x1b[27m" ANSI_RESET);
    }
    sb_free(&plain);
}

/* Extract the selected composer text (paste pills expanded) or NULL when empty. */
char*
tui_sel_comp_extract_locked(tui_app_t* app)
{
    if (!app->sel_active || !app->sel_in_composer) {
        return NULL;
    }
    int      sl0 = app->sel_anchor_line;
    int      sc0 = app->sel_anchor_col;
    int      sl1 = app->sel_end_line;
    int      sc1 = app->sel_end_col;
    tui_sel_normalize(sl0, sc0, sl1, sc1, &sl0, &sc0, &sl1, &sc1);

    const char* comp_text = app->input.data ? app->input.data : "";

    sbuf_t raw = {0};
    for (int li = sl0; li <= sl1 && li < COMP_MAX_LINES; li++) {
        if (li < 0 || li >= app->comp_total_clines) {
            continue;
        }
        size_t start = app->comp_line_start[li];
        size_t end = app->comp_line_end[li];
        int    line_c0 = (li == sl0) ? sc0 : 0;
        int    line_c1 = (li == sl1 && sc1 < INT_MAX) ? (int)(sc1 + 1) : INT_MAX;
        if (line_c0 < 0) {
            line_c0 = 0;
        }
        if (start > end) {
            start = end;
        }
        sbuf_t seg = {0};
        tui_sanitize_plain(comp_text + start, end - start, &seg, false);
        /* Walk the sanitized plain text with identical tab/width expansion. */
        int    col = 0;
        size_t pos = 0;
        sbuf_t line_buf = {0};
        while (pos < seg.len) {
            unsigned char c = (unsigned char)seg.data[pos];
            if (c == '\t') {
                for (int k = 0; k < 4; k++) {
                    if (col >= line_c0 && col < line_c1) {
                        sb_append_n(&line_buf, " ", 1);
                    }
                    col++;
                }
                pos++;
                continue;
            }
            if (c < 0x20 || c == 0x7f) {
                pos++;
                continue;
            }
            int    cw = 0;
            size_t next = utf8_next_char(seg.data, seg.len, pos, &cw);
            if (next <= pos) {
                break;
            }
            bool include = (cw > 0) ? (col < line_c1 && (col + cw) > line_c0) : line_buf.len > 0;
            if (include) {
                sb_append_n(&line_buf, seg.data + pos, next - pos);
            }
            col += cw;
            pos = next;
        }
        if (li != sl1 && line_buf.len > 0) {
            sb_append_n(&line_buf, "\n", 1);
        }
        sb_append_n(&raw, line_buf.data ? line_buf.data : "", line_buf.len);
        sb_free(&line_buf);
        sb_free(&seg);
    }
    if (raw.len == 0) {
        sb_free(&raw);
        return NULL;
    }
    /* Expand paste pills into the final copy text. */
    char* out = tui_expand_paste_pills(app, raw.data ? raw.data : "");
    sb_free(&raw);
    return out;
}

bool
tui_sel_comp_hit(const tui_app_t* app, int row)
{
    if (!app) {
        return false;
    }
    if (app->comp_first_row < 1 || app->comp_vis_clines <= 0) {
        return false;
    }
    return row >= app->comp_first_row && row < app->comp_first_row + app->comp_vis_clines;
}

void
tui_sel_comp_on_down(tui_app_t* app, int vcol, int disp_row)
{
    pthread_mutex_lock(&app->state_lock);
    /* The click hit the composer block (possibly the prompt line); clamp the
     * row into the text-line range so an empty composer still arms dragging. */
    int r = disp_row;
    if (r > app->comp_vis_clines - 1) {
        r = app->comp_vis_clines - 1;
    }
    if (r < 0) {
        r = 0;
    }
    int li = app->comp_scroll + r;
    if (li < 0 || li >= app->comp_total_clines) {
        li = 0;
    }
    int64_t now_ms = tui_monotonic_ms();
    if (app->sel_last_click_ms > 0 && now_ms - app->sel_last_click_ms <= 400 &&
        app->sel_in_composer && li == app->sel_last_click_line && vcol == app->sel_last_click_col) {
        app->sel_click_count = (app->sel_click_count % 3) + 1;
    } else {
        app->sel_click_count = 1;
    }
    app->sel_last_click_ms = now_ms;
    app->sel_last_click_line = li;
    app->sel_last_click_col = vcol;

    app->sel_anchor_line = li;
    app->sel_anchor_col = vcol;
    app->sel_end_line = li;
    app->sel_end_col = vcol;
    app->sel_active = false;
    app->sel_dragging = true;
    app->sel_in_composer = true;

    if (app->sel_click_count == 2) {
        size_t start = app->comp_line_start[li];
        size_t end = app->comp_line_end[li];
        const char* comp_text = app->input.data ? app->input.data : "";
        size_t      comp_len = app->input.len;
        if (end > comp_len) {
            end = comp_len;
        }
        sbuf_t seg = {0};
        tui_sanitize_plain(comp_text + start, end - start, &seg, false);
        int wc0 = 0;
        int wc1 = 0;
        bool found = seg.data && tui_sel_find_word_bounds(seg.data, vcol, &wc0, &wc1);
        sb_free(&seg);
        if (found) {
            app->sel_anchor_col = wc0;
            app->sel_end_col = wc1;
            app->sel_active = true;
        }
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
}

void
tui_sel_comp_on_drag(tui_app_t* app, int vcol, int disp_row)
{
    pthread_mutex_lock(&app->state_lock);
    if (!app->sel_dragging || !app->sel_in_composer) {
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    int r = disp_row;
    if (r > app->comp_vis_clines - 1) {
        r = app->comp_vis_clines - 1;
    }
    if (r < 0) {
        r = 0;
    }
    int li = app->comp_scroll + r;
    if (li < 0 || li >= app->comp_total_clines) {
        li = app->comp_total_clines > 0 ? app->comp_total_clines - 1 : 0;
    }
    if (li < 0) {
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    if (li != app->sel_end_line || vcol != app->sel_end_col) {
        app->sel_end_line = li;
        app->sel_end_col = vcol;
        bool moved = (app->sel_end_line != app->sel_anchor_line ||
                      app->sel_end_col != app->sel_anchor_col);
        app->sel_active = moved;
        if (moved) {
            app->sel_click_count = 1;
        }
        app->dirty = true;
    }
    pthread_mutex_unlock(&app->state_lock);
}

void
tui_sel_comp_on_up(tui_app_t* app, int vcol, int disp_row)
{
    pthread_mutex_lock(&app->state_lock);
    if (!app->sel_dragging || !app->sel_in_composer) {
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    int li = comp_map_row_locked(app, disp_row);
    if (li >= 0) {
        app->sel_end_line = li;
        app->sel_end_col = vcol;
        app->sel_active = (app->sel_end_line != app->sel_anchor_line ||
                           app->sel_end_col != app->sel_anchor_col);
    }
    app->sel_dragging = false;
    bool active = app->sel_active && app->sel_in_composer;
    if (!active) {
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    char* copied = tui_sel_comp_extract_locked(app);
    app->sel_active = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);

    if (copied) {
        size_t len = strlen(copied);
        size_t char_count = tui_count_utf8_chars(copied, len);
        pico_cli_osc52_copy(copied, len);
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->toast_msg,
                 sizeof(app->toast_msg),
                 " Copied %zu chars (OSC52)",
                 char_count);
        app->toast_until_ms = tui_monotonic_ms() + 2000;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        tui_copy_to_clipboard_async(app, copied, len, char_count);
        free(copied);
    } else {
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->toast_msg, sizeof(app->toast_msg), " Nothing to copy");
        app->toast_until_ms = tui_monotonic_ms() + 1500;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
    }
}
#include "cli/tui/coding_tui_priv.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>

size_t
tui_count_utf8_chars(const char* s, size_t len)
{
    size_t count = 0;
    size_t pos = 0;
    while (pos < len) {
        size_t next = utf8_next_char(s, len, pos, NULL);
        if (next <= pos) {
            break;
        }
        count++;
        pos = next;
    }
    return count;
}

static void
map_row_to_line_locked(const tui_app_t* app, int row, int usable_rows, int* out_line, bool* out_clamped_top, bool* out_clamped_bot)
{
    int top = app->view_top_row;
    int bot = top + usable_rows - 1;
    int crow = row;
    if (out_clamped_top) {
        *out_clamped_top = (row < top);
    }
    if (out_clamped_bot) {
        *out_clamped_bot = (row > bot);
    }
    if (crow < top) {
        crow = top;
    }
    if (crow > bot) {
        crow = bot;
    }
    int line = app->view_start_line + (crow - top);
    if (line < 0) {
        line = 0;
    }
    if (line >= app->view_total_lines) {
        line = app->view_total_lines > 0 ? app->view_total_lines - 1 : 0;
    }
    *out_line = line;
}

void
tui_sel_clear_locked(tui_app_t* app)
{
    if (!app) {
        return;
    }
    bool changed = app->sel_active || app->sel_dragging;
    app->sel_active = false;
    app->sel_dragging = false;
    app->sel_in_composer = false;
    app->sel_click_count = 0;
    if (changed) {
        app->dirty = true;
    }
}

void
tui_sel_clear(tui_app_t* app)
{
    if (!app) {
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    tui_sel_clear_locked(app);
    pthread_mutex_unlock(&app->state_lock);
}

void
tui_sel_normalize(int  l0,
                  int  c0,
                  int  l1,
                  int  c1,
                  int* out_l0,
                  int* out_c0,
                  int* out_l1,
                  int* out_c1)
{
    if (l1 < l0 || (l1 == l0 && c1 < c0)) {
        int tl = l0;
        int tc = c0;
        l0 = l1;
        c0 = c1;
        l1 = tl;
        c1 = tc;
    }
    if (out_l0) {
        *out_l0 = l0;
    }
    if (out_c0) {
        *out_c0 = c0;
    }
    if (out_l1) {
        *out_l1 = l1;
    }
    if (out_c1) {
        *out_c1 = c1;
    }
}

/* Composer text column for a terminal column; clamped at 0 because negative
 * values collide with the "no selection" sentinel used by the renderer. */
static int
tui_sel_comp_vcol(const tui_app_t* app, int col)
{
    int vcol = col - 1 - app->comp_pfx_w;
    return vcol > 0 ? vcol : 0;
}

void
tui_sel_on_mouse_down(tui_app_t* app, int col, int row)
{
    if (!app) {
        return;
    }
    if (tui_sel_comp_hit(app, row)) {
        tui_sel_comp_on_down(app, tui_sel_comp_vcol(app, col), row - app->comp_first_row);
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    int usable_rows = app->view_has_scroll_bar ? (app->view_rows - 1) : app->view_rows;
    if (usable_rows <= 0 || app->view_total_lines <= 0 ||
        row < app->view_top_row || row >= app->view_top_row + usable_rows) {
        tui_sel_clear_locked(app);
        pthread_mutex_unlock(&app->state_lock);
        return;
    }

    int line = 0;
    map_row_to_line_locked(app, row, usable_rows, &line, NULL, NULL);
    int     vcol = col > 0 ? col - 1 : 0;
    int64_t now_ms = tui_monotonic_ms();

    if (app->sel_last_click_ms > 0 && now_ms - app->sel_last_click_ms <= 400 &&
        line == app->sel_last_click_line && vcol == app->sel_last_click_col) {
        app->sel_click_count = (app->sel_click_count % 3) + 1;
    } else {
        app->sel_click_count = 1;
    }
    app->sel_last_click_ms = now_ms;
    app->sel_last_click_line = line;
    app->sel_last_click_col = vcol;

    if (app->sel_click_count == 1) {
        app->sel_anchor_line = line;
        app->sel_anchor_col = vcol;
        app->sel_end_line = line;
        app->sel_end_col = vcol;
        app->sel_dragging = true;
        app->sel_active = false;
    } else if (app->sel_click_count == 2) {
        int      cols = app->cols > 0 ? (app->cols < 16 ? 16 : app->cols) : 80;
        vlines_t vl = {0};
        tui_render_build_transcript_lines_locked(app, &vl, cols, app->show_thinking, app->expand_outputs);
        int  wc0 = 0;
        int  wc1 = 0;
        bool found = false;
        if (line >= 0 && (size_t)line < vl.count && vl.items[line].text) {
            found = tui_sel_find_word_bounds(vl.items[line].text, vcol, &wc0, &wc1);
        }
        vl_free(&vl);
        if (found) {
            app->sel_anchor_line = line;
            app->sel_anchor_col = wc0;
            app->sel_end_line = line;
            app->sel_end_col = wc1;
            app->sel_active = true;
            app->sel_dragging = true;
        } else {
            app->sel_anchor_line = line;
            app->sel_anchor_col = vcol;
            app->sel_end_line = line;
            app->sel_end_col = vcol;
            app->sel_active = false;
            app->sel_dragging = true;
        }
    } else {
        int      cols = app->cols > 0 ? (app->cols < 16 ? 16 : app->cols) : 80;
        vlines_t vl = {0};
        tui_render_build_transcript_lines_locked(app, &vl, cols, app->show_thinking, app->expand_outputs);
        int pfx = 0;
        if (line >= 0 && (size_t)line < vl.count) {
            pfx = (int)vl.items[line].prefix_cols;
        }
        vl_free(&vl);
        app->sel_anchor_line = line;
        app->sel_anchor_col = pfx;
        app->sel_end_line = line;
        app->sel_end_col = INT_MAX - 1;
        app->sel_active = true;
        app->sel_dragging = true;
    }

    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
}

void
tui_sel_on_mouse_drag(tui_app_t* app, int col, int row)
{
    if (!app) {
        return;
    }
    if (app->sel_in_composer) {
        tui_sel_comp_on_drag(app, tui_sel_comp_vcol(app, col), row - app->comp_first_row);
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    if (!app->sel_dragging) {
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    int usable_rows = app->view_has_scroll_bar ? (app->view_rows - 1) : app->view_rows;
    if (usable_rows <= 0 || app->view_total_lines <= 0) {
        pthread_mutex_unlock(&app->state_lock);
        return;
    }

    bool scrolled = false;
    if (row < app->view_top_row && app->scroll_offset < app->last_max_scroll) {
        app->scroll_offset++;
        if (app->view_start_line > 0) {
            app->view_start_line--;
        }
        scrolled = true;
    } else if (row >= app->view_top_row + usable_rows && app->scroll_offset > 0) {
        app->scroll_offset--;
        if (app->view_start_line < app->last_max_scroll) {
            app->view_start_line++;
        }
        scrolled = true;
    }

    int line = 0;
    map_row_to_line_locked(app, row, usable_rows, &line, NULL, NULL);
    int vcol = col > 0 ? col - 1 : 0;

    if (scrolled || line != app->sel_end_line || vcol != app->sel_end_col) {
        app->sel_end_line = line;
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
tui_sel_on_mouse_up(tui_app_t* app, int col, int row)
{
    if (!app) {
        return;
    }
    if (app->sel_in_composer) {
        tui_sel_comp_on_up(app, tui_sel_comp_vcol(app, col), row - app->comp_first_row);
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    if (!app->sel_dragging) {
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    int usable_rows = app->view_has_scroll_bar ? (app->view_rows - 1) : app->view_rows;
    if (app->sel_click_count == 1 && usable_rows > 0 && app->view_total_lines > 0) {
        int line = 0;
        map_row_to_line_locked(app, row, usable_rows, &line, NULL, NULL);
        int vcol = col > 0 ? col - 1 : 0;
        app->sel_end_line = line;
        app->sel_end_col = vcol;
        app->sel_active = (app->sel_end_line != app->sel_anchor_line ||
                           app->sel_end_col != app->sel_anchor_col);
    }
    app->sel_dragging = false;

    if (!app->sel_active) {
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        return;
    }

    int      l0 = app->sel_anchor_line;
    int      c0 = app->sel_anchor_col;
    int      l1 = app->sel_end_line;
    int      c1 = app->sel_end_col;
    int      cols = app->cols > 0 ? (app->cols < 16 ? 16 : app->cols) : 80;
    bool     show_think = app->show_thinking;
    bool     expand = app->expand_outputs;
    vlines_t vl = {0};
    sbuf_t   copied = {0};

    tui_render_build_transcript_lines_locked(app, &vl, cols, show_think, expand);
    tui_sel_extract_text(&vl, l0, c0, l1, c1, &copied);
    vl_free(&vl);

    app->sel_active = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);

    if (copied.data && copied.len > 0) {
        size_t char_count = tui_count_utf8_chars(copied.data, copied.len);
        pico_cli_osc52_copy(copied.data, copied.len);
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->toast_msg,
                 sizeof(app->toast_msg),
                 " Copied %zu chars (OSC52)",
                 char_count);
        app->toast_until_ms = tui_monotonic_ms() + 2000;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        tui_copy_to_clipboard_async(app, copied.data, copied.len, char_count);
    } else {
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->toast_msg, sizeof(app->toast_msg), " Nothing to copy");
        app->toast_until_ms = tui_monotonic_ms() + 1500;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
    }
    sb_free(&copied);
}

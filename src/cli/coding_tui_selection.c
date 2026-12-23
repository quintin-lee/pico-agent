#include "cli/coding_tui_priv.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static size_t
skip_ansi_seq(const char* s, size_t len, size_t pos, bool* is_sgr)
{
    if (is_sgr) {
        *is_sgr = false;
    }
    if (pos + 1 >= len || s[pos] != '\x1b') {
        return pos;
    }
    if (s[pos + 1] == '[') {
        size_t j = pos + 2;
        while (j < len && ((unsigned char)s[j] < 0x40 || (unsigned char)s[j] > 0x7e)) {
            j++;
        }
        if (j < len) {
            if (is_sgr && s[j] == 'm') {
                *is_sgr = true;
            }
            return j + 1;
        }
        return len;
    }
    if (s[pos + 1] == ']') {
        size_t j = pos + 2;
        while (j < len) {
            if (s[j] == '\x07') {
                return j + 1;
            }
            if (s[j] == '\x1b' && j + 1 < len && s[j + 1] == '\\') {
                return j + 2;
            }
            j++;
        }
        return len;
    }
    return pos;
}

static size_t
count_utf8_chars(const char* s, size_t len)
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

static uint8_t
classify_word_char(const char* s, size_t len, size_t pos)
{
    if (pos >= len) {
        return 0;
    }
    unsigned char c = (unsigned char)s[pos];
    if (c == ' ' || c == '\t') {
        return 0;
    }
    if (isalnum(c) || c == '_' || c >= 0x80) {
        return 1;
    }
    return 2;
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

void
tui_sel_append_highlighted_line(sbuf_t* dst, const char* ansi_line, int sel_c0, int sel_c1)
{
    if (!dst || !ansi_line) {
        return;
    }
    if (sel_c0 >= sel_c1) {
        sb_append(dst, ansi_line);
        return;
    }
    size_t len = strlen(ansi_line);
    size_t pos = 0;
    int    col = 0;
    bool   in_sel = false;

    while (pos < len) {
        if (ansi_line[pos] == '\x1b') {
            bool   is_sgr = false;
            size_t end = skip_ansi_seq(ansi_line, len, pos, &is_sgr);
            if (end > pos) {
                sb_append_n(dst, ansi_line + pos, end - pos);
                if (in_sel && is_sgr) {
                    sb_append(dst, "\x1b[7m");
                }
                pos = end;
                continue;
            }
        }
        int    cw = 0;
        size_t next = utf8_next_char(ansi_line, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        bool want_sel = (cw > 0) ? (col < sel_c1 && (col + cw) > sel_c0) : in_sel;
        if (want_sel && !in_sel) {
            sb_append(dst, "\x1b[7m");
            in_sel = true;
        } else if (!want_sel && in_sel) {
            sb_append(dst, "\x1b[27m");
            in_sel = false;
        }
        sb_append_n(dst, ansi_line + pos, next - pos);
        col += cw;
        pos = next;
    }
    if (in_sel) {
        sb_append(dst, "\x1b[27m" ANSI_RESET);
    }
}

void
tui_sel_extract_text(const vlines_t* vl, int l0, int c0, int l1, int c1, sbuf_t* out)
{
    if (!vl || vl->count == 0 || !out) {
        return;
    }
    tui_sel_normalize(l0, c0, l1, c1, &l0, &c0, &l1, &c1);
    int max_li = (int)vl->count - 1;
    if (l1 < 0 || l0 > max_li) {
        return;
    }
    if (l0 < 0) {
        l0 = 0;
        c0 = 0;
    }
    if (l1 > max_li) {
        l1 = max_li;
        c1 = INT_MAX - 1;
    }
    int c1_excl = (c1 < INT_MAX) ? (c1 + 1) : INT_MAX;

    for (int li = l0; li <= l1; li++) {
        int line_c0 = 0;
        int line_c1 = INT_MAX;
        if (l0 == l1) {
            line_c0 = c0;
            line_c1 = c1_excl;
        } else if (li == l0) {
            line_c0 = c0;
            line_c1 = INT_MAX;
        } else if (li == l1) {
            line_c0 = 0;
            line_c1 = c1_excl;
        }
        if (line_c0 < 0) {
            line_c0 = 0;
        }

        bool joined = (li > l0) && vl->items[li - 1].soft_wrapped;
        if (li > l0 && !joined) {
            sb_append_n(out, "\n", 1);
        }
        if (joined && line_c0 < (int)vl->items[li].prefix_cols) {
            line_c0 = (int)vl->items[li].prefix_cols;
        }

        const char* text = vl->items[li].text ? vl->items[li].text : "";
        size_t      len = strlen(text);
        size_t      pos = 0;
        int         col = 0;
        bool        prev_included = false;
        sbuf_t      line_buf = {0};

        while (pos < len) {
            if (text[pos] == '\x1b') {
                size_t end = skip_ansi_seq(text, len, pos, NULL);
                if (end > pos) {
                    pos = end;
                    continue;
                }
            }
            int    cw = 0;
            size_t next = utf8_next_char(text, len, pos, &cw);
            if (next <= pos) {
                break;
            }
            bool include = (cw > 0) ? (col < line_c1 && (col + cw) > line_c0) : prev_included;
            if (include) {
                sb_append_n(&line_buf, text + pos, next - pos);
            }
            prev_included = include;
            col += cw;
            pos = next;
        }

        if (!vl->items[li].soft_wrapped) {
            while (line_buf.len > 0 && line_buf.data[line_buf.len - 1] == ' ') {
                line_buf.len--;
            }
            if (line_buf.data) {
                line_buf.data[line_buf.len] = '\0';
            }
        }
        if (line_buf.data && line_buf.len > 0) {
            sb_append_n(out, line_buf.data, line_buf.len);
        }
        sb_free(&line_buf);
    }
}

typedef struct {
    int     col;
    int     end_col;
    uint8_t cls;
} word_glyph_t;

bool
tui_sel_find_word_bounds(const char* ansi_line, int click_col, int* out_c0, int* out_c1)
{
    if (!ansi_line || click_col < 0) {
        return false;
    }
    size_t        len = strlen(ansi_line);
    word_glyph_t* glyphs = NULL;
    size_t        count = 0;
    size_t        cap = 0;
    size_t        pos = 0;
    int           col = 0;

    while (pos < len) {
        if (ansi_line[pos] == '\x1b') {
            size_t end = skip_ansi_seq(ansi_line, len, pos, NULL);
            if (end > pos) {
                pos = end;
                continue;
            }
        }
        int    cw = 0;
        size_t next = utf8_next_char(ansi_line, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        if (cw > 0) {
            if (count >= cap) {
                size_t        ncap = (cap == 0) ? 64 : cap * 2;
                word_glyph_t* ng = (word_glyph_t*)realloc(glyphs, ncap * sizeof(word_glyph_t));
                if (!ng) {
                    free(glyphs);
                    return false;
                }
                glyphs = ng;
                cap = ncap;
            }
            glyphs[count].col = col;
            glyphs[count].end_col = col + cw;
            glyphs[count].cls = classify_word_char(ansi_line, len, pos);
            count++;
            col += cw;
        }
        pos = next;
    }

    size_t hit = count;
    for (size_t i = 0; i < count; i++) {
        if (glyphs[i].col <= click_col && click_col < glyphs[i].end_col) {
            hit = i;
            break;
        }
    }
    if (hit == count) {
        free(glyphs);
        return false;
    }

    uint8_t cls = glyphs[hit].cls;
    size_t  left = hit;
    size_t  right = hit;
    while (left > 0 && glyphs[left - 1].cls == cls) {
        left--;
    }
    while (right + 1 < count && glyphs[right + 1].cls == cls) {
        right++;
    }
    if (out_c0) {
        *out_c0 = glyphs[left].col;
    }
    if (out_c1) {
        *out_c1 = glyphs[right].end_col - 1;
    }
    free(glyphs);
    return true;
}

bool
tui_copy_to_clipboard(const char* text, size_t len, bool* out_sys_copied)
{
    if (out_sys_copied) {
        *out_sys_copied = false;
    }
    if (!text || len == 0) {
        return false;
    }
    pico_cli_osc52_copy(text, len);

    const char* wayland = getenv("WAYLAND_DISPLAY");
    const char* display = getenv("DISPLAY");
    const char* clip_cmd = NULL;
    if (wayland && wayland[0]) {
        clip_cmd = "command -v wl-copy >/dev/null 2>&1 && wl-copy >/dev/null 2>&1";
    } else if (display && display[0]) {
        clip_cmd = "if command -v xclip >/dev/null 2>&1; then xclip -selection clipboard >/dev/null 2>&1; "
                   "elif command -v xsel >/dev/null 2>&1; then xsel --clipboard --input >/dev/null 2>&1; "
                   "else false; fi";
    } else {
        clip_cmd = "command -v pbcopy >/dev/null 2>&1 && pbcopy >/dev/null 2>&1";
    }

    bool sys_copied = false;
    if (clip_cmd) {
        FILE* cp = popen(clip_cmd, "w");
        if (cp) {
            size_t w = fwrite(text, 1, len, cp);
            if (pclose(cp) == 0 && w == len) {
                sys_copied = true;
            }
        }
    }
    if (out_sys_copied) {
        *out_sys_copied = sys_copied;
    }
    return true;
}

void
tui_sel_on_mouse_down(tui_app_t* app, int col, int row)
{
    if (!app) {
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
        if (app->sel_end_line != app->sel_anchor_line || app->sel_end_col != app->sel_anchor_col) {
            app->sel_active = true;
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
        if (app->sel_end_line != app->sel_anchor_line || app->sel_end_col != app->sel_anchor_col) {
            app->sel_active = true;
        }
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
        bool   sys_ok = false;
        size_t char_count = count_utf8_chars(copied.data, copied.len);
        tui_copy_to_clipboard(copied.data, copied.len, &sys_ok);
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->toast_msg,
                 sizeof(app->toast_msg),
                 " Copied %zu chars%s",
                 char_count,
                 sys_ok ? " (OSC52 + clipboard)" : " (OSC52)");
        app->toast_until_ms = tui_monotonic_ms() + 2000;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
    }
    sb_free(&copied);
}

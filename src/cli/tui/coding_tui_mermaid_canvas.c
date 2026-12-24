#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char*
style_color(tm_style_t style, const tui_theme_t* th)
{
    switch (style) {
    case TM_STYLE_TEXT: return th->text;
    case TM_STYLE_BORDER: return th->border_dim;
    case TM_STYLE_ACCENT: return th->accent_bold;
    case TM_STYLE_MUTED: return th->muted;
    case TM_STYLE_EDGE: return th->border_dim;
    default: return NULL;
    }
}

void
tm_clean_inline(const char* src, size_t len, char* dst, size_t cap)
{
    if (!dst || cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src || len == 0) {
        return;
    }
    sbuf_t clean = {0};
    tui_sanitize_plain(src, len, &clean, false);
    const char* p = clean.data ? clean.data : "";
    size_t      o = 0;
    bool        pending_space = false;
    while (*p && o + 1 < cap) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '<') {
            const char* gt = strchr(p + 1, '>');
            if (gt && gt - p <= 12) {
                p = gt + 1;
                pending_space = o > 0;
                continue;
            }
        }
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            if (o > 0) {
                pending_space = true;
            }
            p++;
            continue;
        }
        if (ch < 0x20) {
            p++;
            continue;
        }
        if (pending_space && o + 1 < cap) {
            dst[o++] = ' ';
            pending_space = false;
        }
        dst[o++] = (char)ch;
        p++;
    }
    while (o > 0 && dst[o - 1] == ' ') {
        o--;
    }
    dst[o] = '\0';
    tui_utf8_trim_incomplete_tail(dst);
    sb_free(&clean);
}

bool
tm_push_line(tui_mermaid_result_t* out, const char* ansi_line, int max_cols)
{
    if (!out || !ansi_line) {
        return false;
    }
    if (max_cols < 8) {
        max_cols = 8;
    }
    if (out->count >= TM_MAX_LINES) {
        return false;
    }
    sbuf_t b = {0};
    sb_append_n(&b, "  ", 2);
    int limit = max_cols - 2;
    int used = 0;
    size_t len = strlen(ansi_line);
    size_t pos = 0;
    bool saw_ansi = false;
    while (pos < len) {
        unsigned char ch = (unsigned char)ansi_line[pos];
        if (ch == 0x1b && pos + 1 < len && ansi_line[pos + 1] == '[') {
            size_t start = pos;
            pos += 2;
            while (pos < len && ((unsigned char)ansi_line[pos] < 0x40 ||
                                 (unsigned char)ansi_line[pos] > 0x7e)) {
                pos++;
            }
            if (pos < len) {
                pos++;
            }
            sb_append_n(&b, ansi_line + start, pos - start);
            saw_ansi = true;
            continue;
        }
        if (ch == '\t') {
            if (used + 1 > limit) {
                break;
            }
            sb_append_n(&b, " ", 1);
            used++;
            pos++;
            continue;
        }
        if (ch < 0x20 || ch == 0x7f) {
            pos++;
            continue;
        }
        int    cw = 1;
        size_t next = utf8_next_char(ansi_line, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        if (cw < 0) {
            cw = 0;
        }
        if (used + cw > limit) {
            break;
        }
        sb_append_n(&b, ansi_line + pos, next - pos);
        used += cw;
        pos = next;
    }
    if (saw_ansi) {
        sb_append(&b, ANSI_RESET);
    }
    char* line = b.data ? b.data : strdup("");
    if (!line) {
        sb_free(&b);
        return false;
    }
    char** ni = (char**)realloc(out->lines, (out->count + 1) * sizeof(char*));
    if (!ni) {
        free(line);
        return false;
    }
    out->lines = ni;
    out->lines[out->count++] = line;
    return true;
}

bool
tm_push_plain(tui_mermaid_result_t* out, const char* plain, const char* color, int max_cols)
{
    sbuf_t b = {0};
    if (color && color[0]) {
        sb_printf(&b, "%s%s%s", color, plain ? plain : "", ANSI_RESET);
    } else {
        sb_append(&b, plain ? plain : "");
    }
    bool ok = tm_push_line(out, b.data ? b.data : "", max_cols);
    sb_free(&b);
    return ok;
}

bool
mc_init(tm_canvas_t* c, int w, int h)
{
    if (!c || w <= 0 || h <= 0) {
        return false;
    }
    c->cells = (tm_cell_t*)calloc((size_t)w * (size_t)h, sizeof(tm_cell_t));
    if (!c->cells) {
        return false;
    }
    c->w = w;
    c->h = h;
    return true;
}

void
mc_free(tm_canvas_t* c)
{
    if (!c) {
        return;
    }
    free(c->cells);
    c->cells = NULL;
    c->w = 0;
    c->h = 0;
}

static void
mc_clear_at(tm_canvas_t* c, int x, int y)
{
    if (!c || x < 0 || y < 0 || x >= c->w || y >= c->h) {
        return;
    }
    tm_cell_t* cell = &c->cells[(size_t)y * (size_t)c->w + (size_t)x];
    if (cell->cont && x > 0) {
        tm_cell_t* prev = &c->cells[(size_t)y * (size_t)c->w + (size_t)x - 1];
        memset(prev, 0, sizeof(*prev));
    } else if (!cell->cont && x + 1 < c->w) {
        tm_cell_t* nx = &c->cells[(size_t)y * (size_t)c->w + (size_t)x + 1];
        if (nx->cont) {
            memset(nx, 0, sizeof(*nx));
        }
    }
    memset(cell, 0, sizeof(*cell));
}

void
mc_put(tm_canvas_t* c, int x, int y, const char* glyph, tm_style_t style, tm_kind_t kind)
{
    if (!c || !glyph || x < 0 || y < 0 || x >= c->w || y >= c->h) {
        return;
    }
    size_t glen = strlen(glyph);
    int    cw = 1;
    if (glen > 0) {
        utf8_next_char(glyph, glen, 0, &cw);
    }
    if (cw < 1) {
        cw = 1;
    }
    if (cw > 2) {
        cw = 2;
    }
    if (x + cw > c->w) {
        return;
    }
    mc_clear_at(c, x, y);
    if (cw == 2) {
        mc_clear_at(c, x + 1, y);
    }
    tm_cell_t* cell = &c->cells[(size_t)y * (size_t)c->w + (size_t)x];
    memset(cell, 0, sizeof(*cell));
    memcpy(cell->glyph, glyph, glen < sizeof(cell->glyph) - 1 ? glen : sizeof(cell->glyph) - 1);
    cell->style = (uint8_t)style;
    cell->kind = (uint8_t)kind;
    if (cw == 2) {
        tm_cell_t* next = &c->cells[(size_t)y * (size_t)c->w + (size_t)x + 1];
        memset(next, 0, sizeof(*next));
        next->cont = 1;
        next->style = (uint8_t)style;
        next->kind = (uint8_t)kind;
    }
}

void
mc_put_ascii(tm_canvas_t* c, int x, int y, char ch, tm_style_t style, tm_kind_t kind)
{
    char g[2] = {ch, '\0'};
    mc_put(c, x, y, g, style, kind);
}

void
mc_draw_text(tm_canvas_t* c, int x, int y, const char* text, int max_w,
             tm_style_t style, tm_kind_t kind, bool overwrite)
{
    if (!c || !text || y < 0 || y >= c->h) {
        return;
    }
    if (max_w < 0 || x + max_w > c->w) {
        max_w = c->w - x;
    }
    if (max_w <= 0) {
        return;
    }
    size_t len = strlen(text);
    size_t pos = 0;
    int    used = 0;
    while (pos < len) {
        int    cw = 1;
        size_t next = utf8_next_char(text, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        unsigned char ch = (unsigned char)text[pos];
        if (ch < 0x20 || ch == 0x7f) {
            pos = next;
            continue;
        }
        if (cw < 1) {
            cw = 1;
        }
        if (used + cw > max_w) {
            break;
        }
        int tx = x + used;
        if (tx < 0 || tx + cw > c->w) {
            break;
        }
        tm_cell_t* cell = &c->cells[(size_t)y * (size_t)c->w + (size_t)tx];
        if (cell->cont && tx > 0) {
            cell = &c->cells[(size_t)y * (size_t)c->w + (size_t)tx - 1];
        }
        if (!overwrite && cell->kind != TM_KIND_EMPTY &&
            cell->kind != TM_KIND_EDGE && cell->kind != TM_KIND_LABEL) {
            break;
        }
        char g[8] = {0};
        size_t glen = next - pos;
        if (glen >= sizeof(g)) {
            glen = sizeof(g) - 1;
        }
        memcpy(g, text + pos, glen);
        mc_put(c, tx, y, g, style, kind);
        used += cw;
        pos = next;
    }
}

void
mc_draw_box(tm_canvas_t* c, int x, int y, int w, int h, const char* title,
            tm_style_t border_style, tm_style_t text_style, tm_kind_t kind, bool fill)
{
    if (!c || w < 4 || h < 3) {
        return;
    }
    if (fill) {
        for (int row = y + 1; row < y + h - 1; row++) {
            for (int col = x + 1; col < x + w - 1; col++) {
                mc_put_ascii(c, col, row, ' ', text_style, kind);
            }
        }
    }
    mc_put(c, x, y, "┌", border_style, kind);
    mc_put(c, x + w - 1, y, "┐", border_style, kind);
    mc_put(c, x, y + h - 1, "└", border_style, kind);
    mc_put(c, x + w - 1, y + h - 1, "┘", border_style, kind);
    for (int col = x + 1; col < x + w - 1; col++) {
        mc_put(c, col, y, "─", border_style, kind);
        mc_put(c, col, y + h - 1, "─", border_style, kind);
    }
    for (int row = y + 1; row < y + h - 1; row++) {
        mc_put(c, x, row, "│", border_style, kind);
        mc_put(c, x + w - 1, row, "│", border_style, kind);
    }
    if (title && title[0] && w >= 8) {
        int tw = w - 6;
        if (tw > 0) {
            char clip[128] = {0};
            tm_clean_inline(title, strlen(title), clip, sizeof(clip));
            if (clip[0]) {
                int shown = utf8_display_width(clip, strlen(clip));
                if (shown > tw) {
                    int keep = 0;
                    size_t pos = 0;
                    size_t len = strlen(clip);
                    while (pos < len) {
                        int cw = 0;
                        size_t next = utf8_next_char(clip, len, pos, &cw);
                        if (next <= pos || keep + cw > tw - 1) {
                            break;
                        }
                        keep += cw;
                        pos = next;
                    }
                    clip[pos] = '\0';
                    if (keep + 1 <= tw && pos + 3 < sizeof(clip)) {
                        memcpy(clip + pos, "…", 4);
                    }
                }
                mc_put_ascii(c, x + 2, y, ' ', border_style, kind);
                mc_draw_text(c, x + 3, y, clip, tw, text_style, kind, true);
            }
        }
    }
}

void
mc_line_mask(tm_canvas_t* c, int x, int y, uint8_t mask)
{
    if (!c || x < 0 || y < 0 || x >= c->w || y >= c->h || mask == 0) {
        return;
    }
    tm_cell_t* cell = &c->cells[(size_t)y * (size_t)c->w + (size_t)x];
    if (cell->kind == TM_KIND_NODE || cell->cont) {
        return;
    }
    if (cell->kind == TM_KIND_EDGE) {
        mask |= cell->line_mask;
    }
    static const char* glyphs[16] = {
        " ", "╵", "╷", "│", "╴", "┘", "┐", "┤",
        "╶", "└", "┌", "├", "─", "┴", "┬", "┼"
    };
    mc_put(c, x, y, glyphs[mask & 15], TM_STYLE_EDGE, TM_KIND_EDGE);
    cell = &c->cells[(size_t)y * (size_t)c->w + (size_t)x];
    cell->line_mask = mask & 15;
}

void
mc_hline(tm_canvas_t* c, int x0, int x1, int y)
{
    if (!c || y < 0 || y >= c->h) {
        return;
    }
    if (x0 > x1) {
        int t = x0;
        x0 = x1;
        x1 = t;
    }
    if (x0 < 0) x0 = 0;
    if (x1 >= c->w) x1 = c->w - 1;
    for (int x = x0; x <= x1; x++) {
        mc_line_mask(c, x, y, (uint8_t)(4 | 8));
    }
}

void
mc_vline(tm_canvas_t* c, int x, int y0, int y1)
{
    if (!c || x < 0 || x >= c->w) {
        return;
    }
    if (y0 > y1) {
        int t = y0;
        y0 = y1;
        y1 = t;
    }
    if (y0 < 0) y0 = 0;
    if (y1 >= c->h) y1 = c->h - 1;
    for (int y = y0; y <= y1; y++) {
        mc_line_mask(c, x, y, (uint8_t)(1 | 2));
    }
}

void
mc_put_edge_marker(tm_canvas_t* c, int x, int y, const char* glyph)
{
    if (!c || x < 0 || y < 0 || x >= c->w || y >= c->h) {
        return;
    }
    tm_cell_t* cell = &c->cells[(size_t)y * (size_t)c->w + (size_t)x];
    if (cell->kind == TM_KIND_NODE || cell->kind == TM_KIND_LABEL) {
        return;
    }
    mc_put(c, x, y, glyph, TM_STYLE_EDGE, TM_KIND_EDGE);
}

bool
tm_canvas_emit(tm_canvas_t* c, const tui_theme_t* th, int max_cols, tui_mermaid_result_t* out)
{
    if (!c || !th || !out) {
        return false;
    }
    for (int y = 0; y < c->h; y++) {
        int last = -1;
        for (int x = 0; x < c->w; x++) {
            tm_cell_t* cell = &c->cells[(size_t)y * (size_t)c->w + (size_t)x];
            if (cell->kind != TM_KIND_EMPTY) {
                last = x;
            }
        }
        if (last < 0) {
            continue;
        }
        sbuf_t line = {0};
        tm_style_t cur = TM_STYLE_NONE;
        bool colored = false;
        for (int x = 0; x <= last; x++) {
            tm_cell_t* cell = &c->cells[(size_t)y * (size_t)c->w + (size_t)x];
            if (cell->cont) {
                continue;
            }
            tm_style_t st = (tm_style_t)cell->style;
            if (st != cur) {
                if (cur != TM_STYLE_NONE || colored) {
                    sb_append(&line, ANSI_RESET);
                }
                cur = st;
                colored = (st != TM_STYLE_NONE);
                if (colored) {
                    const char* color = style_color(st, th);
                    if (color) {
                        sb_append(&line, color);
                    }
                }
            }
            if (cell->kind == TM_KIND_EMPTY || cell->glyph[0] == '\0') {
                sb_append_n(&line, " ", 1);
            } else {
                sb_append(&line, cell->glyph);
            }
        }
        if (cur != TM_STYLE_NONE || colored) {
            sb_append(&line, ANSI_RESET);
        }
        if (!tm_push_line(out, line.data ? line.data : "", max_cols)) {
            sb_free(&line);
            return false;
        }
        sb_free(&line);
    }
    return out->count > 0;
}

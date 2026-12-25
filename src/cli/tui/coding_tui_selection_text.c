#include "cli/tui/coding_tui_priv.h"

#include <ctype.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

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

        bool is_soft_cont = (li > 0) && vl->items[li - 1].soft_wrapped;
        bool joined = (li > l0) && is_soft_cont;
        if (li > l0 && !joined) {
            sb_append_n(out, "\n", 1);
        }
        if (is_soft_cont && line_c0 < (int)vl->items[li].prefix_cols) {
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

        if (!vl->items[li].soft_wrapped && line_c1 >= col) {
            bool has_non_space = false;
            if (line_buf.data) {
                for (size_t i = 0; i < line_buf.len; i++) {
                    if (line_buf.data[i] != ' ') {
                        has_non_space = true;
                        break;
                    }
                }
            }
            if (l0 != l1 || has_non_space) {
                while (line_buf.len > 0 && line_buf.data[line_buf.len - 1] == ' ') {
                    line_buf.len--;
                }
                if (line_buf.data) {
                    line_buf.data[line_buf.len] = '\0';
                }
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

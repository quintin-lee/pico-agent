#include "cli/coding_tui_priv.h"

#include <wchar.h>
#include <wctype.h>

size_t
utf8_next_char(const char* s, size_t len, size_t pos, int* out_width)
{
    if (pos >= len) {
        if (out_width) {
            *out_width = 0;
        }
        return pos;
    }
    unsigned char c = (unsigned char)s[pos];
    if (c < 0x80) {
        if (out_width) {
            *out_width = (c == '\t') ? 4 : (c < 0x20 || c == 0x7f ? 0 : 1);
        }
        return pos + 1;
    }
    wchar_t   wc = 0;
    mbstate_t mbs;
    memset(&mbs, 0, sizeof(mbs));
    size_t consumed = mbrtowc(&wc, s + pos, len - pos, &mbs);
    if (consumed == (size_t)-1 || consumed == (size_t)-2 || consumed == 0) {
        size_t adv = 1;
        while (pos + adv < len && ((unsigned char)s[pos + adv] & 0xC0) == 0x80) {
            adv++;
        }
        if (out_width) {
            *out_width = 1;
        }
        return pos + adv;
    }
    int w = wcwidth(wc);
    if (w < 0) {
        w = 0;
    }
    if (out_width) {
        *out_width = w;
    }
    return pos + consumed;
}

size_t
utf8_prev_char(const char* s, size_t pos)
{
    if (pos == 0) {
        return 0;
    }
    size_t p = pos - 1;
    while (p > 0 && ((unsigned char)s[p] & 0xC0) == 0x80) {
        p--;
    }
    return p;
}

int
utf8_display_width(const char* s, size_t len)
{
    int    w = 0;
    size_t pos = 0;
    while (pos < len) {
        int    cw = 0;
        size_t next = utf8_next_char(s, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        w += cw;
        pos = next;
    }
    return w;
}

int
sb_append_clipped(sbuf_t* dst, const char* plain, int max_cols)
{
    if (!plain || max_cols <= 0) {
        return 0;
    }
    size_t len = strlen(plain);
    size_t pos = 0;
    int    col = 0;
    while (pos < len) {
        if (plain[pos] == '\n' || plain[pos] == '\r') {
            break;
        }
        if (plain[pos] == '\t') {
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
        if ((unsigned char)plain[pos] < 0x20 || (unsigned char)plain[pos] == 0x7f) {
            pos++;
            continue;
        }
        int    cw = 0;
        size_t next = utf8_next_char(plain, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        if (col + cw > max_cols) {
            break;
        }
        sb_append_n(dst, plain + pos, next - pos);
        col += cw;
        pos = next;
    }
    return col;
}

void
tui_sanitize_plain(const char* src, size_t len, sbuf_t* out, bool keep_newlines)
{
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\x1b') {
            if (i + 1 < len) {
                unsigned char n1 = (unsigned char)src[i + 1];
                if (n1 == '[') {
                    size_t j = i + 2;
                    while (j < len && ((unsigned char)src[j] < 0x40 || (unsigned char)src[j] > 0x7e)) {
                        j++;
                    }
                    i = (j < len) ? (j + 1) : len;
                    continue;
                }
                if (n1 == ']') {
                    size_t j = i + 2;
                    while (j < len) {
                        if (src[j] == '\x07') {
                            j++;
                            break;
                        }
                        if (src[j] == '\x1b' && j + 1 < len && src[j + 1] == '\\') {
                            j += 2;
                            break;
                        }
                        j++;
                    }
                    i = j;
                    continue;
                }
                if (n1 == '(' || n1 == ')' || n1 == '*' || n1 == '+' || n1 == 'O') {
                    i = (i + 2 < len) ? (i + 3) : len;
                    continue;
                }
                i += 2;
                continue;
            }
            i++;
            continue;
        }
        if (c == '\t') {
            sb_append_n(out, "    ", 4);
            i++;
            continue;
        }
        if (c == '\r') {
            if (keep_newlines) {
                sb_append_n(out, "\n", 1);
            }
            if (i + 1 < len && src[i + 1] == '\n') {
                i++;
            }
            i++;
            continue;
        }
        if (c == '\n') {
            if (keep_newlines) {
                sb_append_n(out, "\n", 1);
            }
            i++;
            continue;
        }
        if (c < 0x20 || c == 0x7f) {
            i++;
            continue;
        }
        sb_append_n(out, src + i, 1);
        i++;
    }
}

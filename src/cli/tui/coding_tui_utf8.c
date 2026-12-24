#include "cli/tui/coding_tui_priv.h"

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

int
sb_append_clipped_ellipsis(sbuf_t* dst, const char* plain, int max_cols)
{
    if (!plain || max_cols <= 0) {
        return 0;
    }
    size_t len = strlen(plain);
    size_t pos = 0;
    int    total_w = 0;
    while (pos < len) {
        if (plain[pos] == '\n' || plain[pos] == '\r') {
            break;
        }
        if (plain[pos] == '\t') {
            total_w += 4;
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
        total_w += cw;
        pos = next;
    }
    if (total_w <= max_cols) {
        return sb_append_clipped(dst, plain, max_cols);
    }

    int ell_w = utf8_display_width("…", 3);
    if (ell_w <= 0) {
        ell_w = 1;
    }
    if (max_cols < ell_w) {
        return 0;
    }
    if (max_cols == ell_w) {
        sb_append_n(dst, "…", 3);
        return ell_w;
    }

    int    budget = max_cols - ell_w;
    size_t start_dst_len = dst->len;
    size_t last_ns_len = start_dst_len;
    int    last_ns_col = 0;
    bool   saw_ns = false;
    int    col = 0;
    pos = 0;
    while (pos < len) {
        if (plain[pos] == '\n' || plain[pos] == '\r') {
            break;
        }
        if (plain[pos] == '\t') {
            int take = (budget - col < 4) ? (budget - col) : 4;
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
        if (col + cw > budget) {
            break;
        }
        bool is_sp = (next - pos == 1 && plain[pos] == ' ');
        sb_append_n(dst, plain + pos, next - pos);
        col += cw;
        if (!is_sp) {
            saw_ns = true;
            last_ns_len = dst->len;
            last_ns_col = col;
        }
        pos = next;
    }
    if (saw_ns && last_ns_len < dst->len) {
        dst->len = last_ns_len;
        if (dst->data) {
            dst->data[dst->len] = '\0';
        }
        col = last_ns_col;
    }
    sb_append_n(dst, "…", 3);
    return col + ell_w;
}

void
tui_utf8_trim_incomplete_tail(char* buf)
{
    if (!buf) {
        return;
    }
    size_t len = strlen(buf);
    if (len == 0) {
        return;
    }
    size_t i = len;
    while (i > 0 && ((unsigned char)buf[i - 1] & 0xC0) == 0x80) {
        i--;
    }
    if (i == 0) {
        buf[0] = '\0';
        return;
    }
    unsigned char lead = (unsigned char)buf[i - 1];
    size_t        need = 1;
    if ((lead & 0x80) == 0x00) {
        need = 1;
    } else if ((lead & 0xE0) == 0xC0) {
        need = 2;
    } else if ((lead & 0xF0) == 0xE0) {
        need = 3;
    } else if ((lead & 0xF8) == 0xF0) {
        need = 4;
    } else {
        buf[i - 1] = '\0';
        return;
    }
    if (len - (i - 1) < need) {
        buf[i - 1] = '\0';
    }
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

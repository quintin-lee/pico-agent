#include "cli/tui/coding_tui_priv.h"

#include <stdlib.h>
#include <string.h>

void
vl_push_wrapped_cont(vlines_t*   vl,
                     const char* first_prefix,
                     const char* cont_prefix,
                     const char* style,
                     const char* text,
                     int         max_cols)
{
    if (max_cols < 12) {
        max_cols = 12;
    }
    const char* fpfx = first_prefix ? first_prefix : "";
    const char* cpfx = cont_prefix ? cont_prefix : fpfx;
    const char* sty = style ? style : "";
    const char* raw = text ? text : "";
    sbuf_t      san = {0};
    const char* src = raw;
    if (raw[0] != '\0') {
        tui_sanitize_plain(raw, strlen(raw), &san, true);
        src = san.data ? san.data : "";
    }
    int fpfx_w = utf8_display_width(fpfx, strlen(fpfx));
    int cpfx_w = utf8_display_width(cpfx, strlen(cpfx));
    int favail = max_cols - fpfx_w;
    int cavail = max_cols - cpfx_w;
    if (favail < 4) {
        favail = 4;
    }
    if (cavail < 4) {
        cavail = 4;
    }

    if (src[0] == '\0') {
        sbuf_t b = {0};
        sb_printf(&b, "%s%s%s", sty, fpfx, ANSI_RESET);
        vl_push_owned(vl, b.data ? b.data : strdup(""));
        sb_free(&san);
        return;
    }

    bool        first_line = true;
    const char* p = src;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      seg_len = nl ? (size_t)(nl - p) : strlen(p);
        while (seg_len > 0 && p[seg_len - 1] == '\r') {
            seg_len--;
        }

        if (seg_len == 0) {
            const char* pfx = first_line ? fpfx : cpfx;
            sbuf_t      b = {0};
            sb_printf(&b, "%s%s%s", sty, pfx, ANSI_RESET);
            vl_push_owned(vl, b.data ? b.data : strdup(""));
            first_line = false;
        } else {
            size_t pos = 0;
            while (pos < seg_len) {
                const char* pfx = first_line ? fpfx : cpfx;
                int         avail = first_line ? favail : cavail;
                size_t      start = pos;
                int         cur_w = 0;
                while (pos < seg_len) {
                    int    cw = 0;
                    size_t next = utf8_next_char(p, seg_len, pos, &cw);
                    if (next <= pos) {
                        break;
                    }
                    if (cur_w > 0 && cur_w + cw > avail) {
                        break;
                    }
                    cur_w += cw;
                    pos = next;
                }
                if (pos == start) {
                    pos = utf8_next_char(p, seg_len, pos, NULL);
                }
                bool     wraps_next = (pos < seg_len);
                uint16_t pfx_cols = (uint16_t)(first_line ? fpfx_w : cpfx_w);
                sbuf_t   b = {0};
                sb_append(&b, sty);
                sb_append(&b, pfx);
                sb_append_n(&b, p + start, pos - start);
                sb_append(&b, ANSI_RESET);
                vl_push_owned_ex(vl, b.data ? b.data : strdup(""), wraps_next, pfx_cols);
                first_line = false;
            }
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    sb_free(&san);
}

void
vl_push_wrapped(vlines_t*   vl,
                const char* prefix,
                const char* style,
                const char* text,
                int         max_cols)
{
    vl_push_wrapped_cont(vl, prefix, prefix, style, text, max_cols);
}

void
vl_push_wrapped_styled_cont(vlines_t*   vl,
                            const char* first_prefix,
                            const char* cont_prefix,
                            const char* prefix_style,
                            const char* styled_text,
                            int         max_cols)
{
    if (max_cols < 12) {
        max_cols = 12;
    }
    const char* fpfx = first_prefix ? first_prefix : "";
    const char* cpfx = cont_prefix ? cont_prefix : fpfx;
    const char* psty = prefix_style ? prefix_style : "";
    const char* src = styled_text ? styled_text : "";
    int         fpfx_w = utf8_display_width(fpfx, strlen(fpfx));
    int         cpfx_w = utf8_display_width(cpfx, strlen(cpfx));
    int         favail = max_cols - fpfx_w;
    int         cavail = max_cols - cpfx_w;
    if (favail < 4) {
        favail = 4;
    }
    if (cavail < 4) {
        cavail = 4;
    }

    size_t len = strlen(src);
    size_t pos = 0;
    sbuf_t line = {0};
    int    cur_w = 0;
    int    avail = favail;
    bool   first_line = true;
    bool   started = false;
    char   active_sgr[256] = {0};
    size_t active_sgr_len = 0;
    char   active_osc[1024] = {0};
    size_t active_osc_len = 0;

    while (pos < len) {
        if (!started) {
            const char* pfx = first_line ? fpfx : cpfx;
            avail = first_line ? favail : cavail;
            sb_append(&line, psty);
            sb_append(&line, pfx);
            sb_append(&line, ANSI_RESET);
            if (active_osc_len > 0) {
                sb_append_n(&line, active_osc, active_osc_len);
            }
            if (active_sgr_len > 0) {
                sb_append_n(&line, active_sgr, active_sgr_len);
            }
            started = true;
            cur_w = 0;
        }
        if (src[pos] == '\x1b' && pos + 1 < len && src[pos + 1] == '[') {
            size_t j = pos + 2;
            while (j < len && !((unsigned char)src[j] >= 0x40 && (unsigned char)src[j] <= 0x7e)) {
                j++;
            }
            if (j < len) {
                size_t slen = j - pos + 1;
                sb_append_n(&line, src + pos, slen);
                if (src[j] == 'm') {
                    if ((slen == 4 && memcmp(src + pos, "\x1b[0m", 4) == 0) ||
                        (slen == 3 && memcmp(src + pos, "\x1b[m", 3) == 0)) {
                        active_sgr[0] = '\0';
                        active_sgr_len = 0;
                    } else if (active_sgr_len + slen < sizeof(active_sgr)) {
                        memcpy(active_sgr + active_sgr_len, src + pos, slen);
                        active_sgr_len += slen;
                        active_sgr[active_sgr_len] = '\0';
                    }
                }
                pos = j + 1;
                continue;
            }
        }
        if (src[pos] == '\x1b' && pos + 1 < len && src[pos + 1] == ']') {
            size_t j = pos + 2;
            size_t term = 0;
            while (j < len) {
                if (src[j] == '\x07') {
                    j++;
                    term = 1;
                    break;
                }
                if (src[j] == '\x1b' && j + 1 < len && src[j + 1] == '\\') {
                    j += 2;
                    term = 2;
                    break;
                }
                j++;
            }
            if (term) {
                size_t slen = j - pos;
                sb_append_n(&line, src + pos, slen);
                if (slen >= 5 && memcmp(src + pos, "\x1b]8;", 4) == 0) {
                    const char* semi = memchr(src + pos + 4, ';', slen - 4 - term);
                    if (semi) {
                        size_t uri_len = slen - term - (size_t)(semi - (src + pos)) - 1;
                        if (uri_len == 0) {
                            active_osc[0] = '\0';
                            active_osc_len = 0;
                        } else if (slen < sizeof(active_osc)) {
                            memcpy(active_osc, src + pos, slen);
                            active_osc_len = slen;
                            active_osc[slen] = '\0';
                        }
                    }
                }
                pos = j;
                continue;
            }
            sb_append_n(&line, src + pos, len - pos);
            pos = len;
            continue;
        }
        if (src[pos] == '\x1b' && pos + 1 < len) {
            sb_append_n(&line, src + pos, 2);
            pos += 2;
            continue;
        }
        int    cw = 0;
        size_t next = utf8_next_char(src, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        if (cur_w > 0 && cur_w + cw > avail) {
            if (active_osc_len > 0) {
                sb_append(&line, "\x1b]8;;\x1b\\");
            }
            sb_append(&line, ANSI_RESET);
            vl_push_owned_ex(vl,
                             line.data ? line.data : strdup(""),
                             true,
                             (uint16_t)(first_line ? fpfx_w : cpfx_w));
            line = (sbuf_t){0};
            started = false;
            first_line = false;
            continue;
        }
        sb_append_n(&line, src + pos, next - pos);
        cur_w += cw;
        pos = next;
    }

    if (!started) {
        sb_append(&line, psty);
        sb_append(&line, fpfx);
    }
    if (active_osc_len > 0) {
        sb_append(&line, "\x1b]8;;\x1b\\");
    }
    sb_append(&line, ANSI_RESET);
    vl_push_owned_ex(vl,
                     line.data ? line.data : strdup(""),
                     false,
                     (uint16_t)(first_line ? fpfx_w : cpfx_w));
}

void
vl_push_wrapped_styled(vlines_t*   vl,
                       const char* prefix,
                       const char* prefix_style,
                       const char* styled_text,
                       int         max_cols)
{
    vl_push_wrapped_styled_cont(vl, prefix, prefix, prefix_style, styled_text, max_cols);
}

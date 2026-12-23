#include "cli/coding_tui_priv.h"

#include <stdlib.h>
#include <string.h>

void
vl_push_owned(vlines_t* vl, char* s)
{
    if (vl->count >= vl->cap) {
        size_t   ncap = (vl->cap == 0) ? 128 : vl->cap * 2;
        vline_t* ni = (vline_t*)realloc(vl->items, ncap * sizeof(vline_t));
        if (!ni) {
            free(s);
            return;
        }
        vl->items = ni;
        vl->cap = ncap;
    }
    vl->items[vl->count++].text = s;
}

void
vl_free(vlines_t* vl)
{
    for (size_t i = 0; i < vl->count; i++) {
        free(vl->items[i].text);
    }
    free(vl->items);
    vl->items = NULL;
    vl->count = 0;
    vl->cap = 0;
}

void
vl_push_wrapped(vlines_t*   vl,
                const char* prefix,
                const char* style,
                const char* text,
                int         max_cols)
{
    if (max_cols < 12) {
        max_cols = 12;
    }
    const char* pfx = prefix ? prefix : "";
    const char* sty = style ? style : "";
    const char* raw = text ? text : "";
    sbuf_t      san = {0};
    const char* src = raw;
    if (raw[0] != '\0') {
        tui_sanitize_plain(raw, strlen(raw), &san, true);
        src = san.data ? san.data : "";
    }
    int pfx_w = utf8_display_width(pfx, strlen(pfx));
    int avail = max_cols - pfx_w;
    if (avail < 4) {
        avail = 4;
    }

    if (src[0] == '\0') {
        sbuf_t b = {0};
        sb_printf(&b, "%s%s%s", sty, pfx, ANSI_RESET);
        vl_push_owned(vl, b.data ? b.data : strdup(""));
        sb_free(&san);
        return;
    }

    const char* p = src;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      seg_len = nl ? (size_t)(nl - p) : strlen(p);
        while (seg_len > 0 && p[seg_len - 1] == '\r') {
            seg_len--;
        }

        if (seg_len == 0) {
            sbuf_t b = {0};
            sb_printf(&b, "%s%s%s", sty, pfx, ANSI_RESET);
            vl_push_owned(vl, b.data ? b.data : strdup(""));
        } else {
            size_t pos = 0;
            while (pos < seg_len) {
                size_t start = pos;
                int    cur_w = 0;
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
                sbuf_t b = {0};
                sb_append(&b, sty);
                sb_append(&b, pfx);
                sb_append_n(&b, p + start, pos - start);
                sb_append(&b, ANSI_RESET);
                vl_push_owned(vl, b.data ? b.data : strdup(""));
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
vl_push_wrapped_styled(vlines_t*   vl,
                       const char* prefix,
                       const char* prefix_style,
                       const char* styled_text,
                       int         max_cols)
{
    if (max_cols < 12) {
        max_cols = 12;
    }
    const char* pfx = prefix ? prefix : "";
    const char* psty = prefix_style ? prefix_style : "";
    const char* src = styled_text ? styled_text : "";
    int         pfx_w = utf8_display_width(pfx, strlen(pfx));
    int         avail = max_cols - pfx_w;
    if (avail < 4) {
        avail = 4;
    }

    size_t len = strlen(src);
    size_t pos = 0;
    sbuf_t line = {0};
    int    cur_w = 0;
    bool   started = false;
    char   active_sgr[64] = {0};

    while (pos < len) {
        if (!started) {
            sb_append(&line, psty);
            sb_append(&line, pfx);
            sb_append(&line, ANSI_RESET);
            if (active_sgr[0]) {
                sb_append(&line, active_sgr);
            }
            started = true;
            cur_w = 0;
        }
        if (src[pos] == '\x1b' && pos + 1 < len && src[pos + 1] == '[') {
            size_t j = pos + 2;
            while (j < len && src[j] != 'm') {
                j++;
            }
            if (j < len) {
                size_t slen = j - pos + 1;
                sb_append_n(&line, src + pos, slen);
                if (slen == 4 && memcmp(src + pos, "\x1b[0m", 4) == 0) {
                    active_sgr[0] = '\0';
                } else if (slen < sizeof(active_sgr)) {
                    memcpy(active_sgr, src + pos, slen);
                    active_sgr[slen] = '\0';
                }
                pos = j + 1;
                continue;
            }
        }
        int    cw = 0;
        size_t next = utf8_next_char(src, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        if (cur_w > 0 && cur_w + cw > avail) {
            sb_append(&line, ANSI_RESET);
            vl_push_owned(vl, line.data ? line.data : strdup(""));
            line = (sbuf_t){0};
            started = false;
            continue;
        }
        sb_append_n(&line, src + pos, next - pos);
        cur_w += cw;
        pos = next;
    }

    if (!started) {
        sb_append(&line, psty);
        sb_append(&line, pfx);
    }
    sb_append(&line, ANSI_RESET);
    vl_push_owned(vl, line.data ? line.data : strdup(""));
}

#include "cli/tui/coding_tui_markdown_priv.h"

#include <stdlib.h>
#include <string.h>

static size_t
line_span(const char* s, size_t* out_len)
{
    const char* nl = strchr(s, '\n');
    size_t      len = nl ? (size_t)(nl - s) : strlen(s);
    *out_len = len;
    return nl ? (size_t)(nl - s) + 1 : len;
}

static bool
parse_quote_line(const char* s, size_t len, int* out_depth, size_t* out_off)
{
    size_t i = 0;
    int    lead = 0;
    while (i < len && s[i] == ' ' && lead < 3) {
        i++;
        lead++;
    }
    if (i >= len || s[i] != '>') {
        return false;
    }
    int    depth = 0;
    size_t content_off = i;
    while (i < len && s[i] == '>') {
        depth++;
        i++;
        if (i < len && s[i] == ' ') {
            i++;
        }
        content_off = i;
        if (i < len && s[i] == '>') {
            continue;
        }
        size_t j = i;
        while (j < len && s[j] == ' ') {
            j++;
        }
        if (j > i && j < len && s[j] == '>') {
            i = j;
            continue;
        }
        break;
    }
    if (depth > 6) {
        depth = 6;
    }
    *out_depth = depth;
    *out_off = content_off;
    return true;
}

static bool
is_blank_span(const char* s, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (s[i] != ' ' && s[i] != '\t' && s[i] != '\r') {
            return false;
        }
    }
    return true;
}

size_t
coding_tui_markdown_priv_render_quote(vlines_t*          vl,
                                     const char*        start,
                                     int                max_cols,
                                     const tui_theme_t* th)
{
    const char* cur = start;
    int         last_depth = 0;
    size_t      content_off = 0;
    size_t      len = 0;
    if (!parse_quote_line(cur, line_span(cur, &len), &last_depth, &content_off)) {
        return 0;
    }
    const char* p = cur;
    while (*p) {
        size_t span = line_span(p, &len);
        size_t trimmed_len = len;
        if (trimmed_len > 0 && p[trimmed_len - 1] == '\r') {
            trimmed_len--;
        }
        int    depth = 0;
        size_t off = 0;
        if (!parse_quote_line(p, trimmed_len, &depth, &off)) {
            break;
        }
        sbuf_t pfx = {0};
        sb_append(&pfx, "  ");
        for (int d = 0; d < depth; d++) {
            sb_append(&pfx, "▎ ");
        }
        size_t content_len = trimmed_len > off ? trimmed_len - off : 0;
        const char* content = p + off;
        bool   empty = is_blank_span(content, content_len);
        if (empty) {
            size_t plen = pfx.len;
            while (plen > 0 && pfx.data[plen - 1] == ' ') {
                plen--;
            }
            sbuf_t line = {0};
            sb_append(&line, th->border_dim);
            sb_append_n(&line, pfx.data ? pfx.data : "", plen);
            sb_append(&line, ANSI_RESET);
            vl_push_owned(vl, line.data ? line.data : strdup(""));
        } else {
            const char* base = th->is_mono ? NULL : "\x1b[3m";
            sbuf_t      styled = {0};
            char*       tmp = (char*)malloc(content_len + 1);
            if (tmp) {
                memcpy(tmp, content, content_len);
                tmp[content_len] = '\0';
                coding_tui_markdown_priv_format_inline(tmp, &styled, th, base);
                free(tmp);
            }
            int pfx_w = coding_tui_markdown_priv_visible_width(pfx.data ? pfx.data : "");
            char cpfx[32];
            if (pfx_w < 0) {
                pfx_w = 0;
            }
            if ((size_t)pfx_w >= sizeof(cpfx)) {
                pfx_w = (int)sizeof(cpfx) - 1;
            }
            memset(cpfx, ' ', (size_t)pfx_w);
            cpfx[pfx_w] = '\0';
            vl_push_wrapped_styled_cont(vl,
                                        pfx.data ? pfx.data : "  ",
                                        cpfx,
                                        th->border_dim,
                                        styled.data ? styled.data : "",
                                        max_cols);
            sb_free(&styled);
        }
        sb_free(&pfx);
        if (span == 0 || p[span - 1] != '\n') {
            p += span;
            break;
        }
        p += span;
    }
    return (size_t)(p - start);
}

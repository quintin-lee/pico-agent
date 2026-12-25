#include "cli/tui/coding_tui_markdown_list_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

size_t
coding_tui_markdown_priv_list_line_span(const char* s, size_t* out_len)
{
    const char* nl = strchr(s, '\n');
    size_t      len = nl ? (size_t)(nl - s) : strlen(s);
    *out_len = len;
    return nl ? (size_t)(nl - s) + 1 : len;
}

size_t
coding_tui_markdown_priv_list_trim_cr(const char* s, size_t len)
{
    (void)s;
    while (len > 0 && s[len - 1] == '\r') {
        len--;
    }
    return len;
}

bool
coding_tui_markdown_priv_list_is_blank(const char* s, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (s[i] != ' ' && s[i] != '\t' && s[i] != '\r') {
            return false;
        }
    }
    return true;
}

int
coding_tui_markdown_priv_list_indent(const char* s, size_t len, size_t* out_pos)
{
    int    indent = 0;
    size_t i = 0;
    while (i < len) {
        if (s[i] == ' ') {
            indent++;
            i++;
        } else if (s[i] == '\t') {
            indent += 4;
            i++;
        } else {
            break;
        }
    }
    if (out_pos) {
        *out_pos = i;
    }
    return indent;
}

bool
coding_tui_markdown_priv_list_parse_marker(const char* s, size_t len, md_list_marker_t* m)
{
    memset(m, 0, sizeof(*m));
    size_t pos = 0;
    m->indent = coding_tui_markdown_priv_list_indent(s, len, &pos);
    if (pos >= len) {
        return false;
    }
    if (s[pos] == '-' || s[pos] == '*' || s[pos] == '+') {
        if (pos + 1 >= len || (s[pos + 1] != ' ' && s[pos + 1] != '\t')) {
            return false;
        }
        pos += 2;
        if (pos + 3 <= len && s[pos] == '[' && s[pos + 2] == ']' &&
            (s[pos + 1] == ' ' || s[pos + 1] == 'x' || s[pos + 1] == 'X')) {
            bool boundary = (pos + 3 == len) || s[pos + 3] == ' ' || s[pos + 3] == '\t';
            if (boundary) {
                m->task = true;
                m->task_state = s[pos + 1];
                pos += 3;
                if (pos < len && (s[pos] == ' ' || s[pos] == '\t')) {
                    pos++;
                }
            }
        }
        m->content_off = pos;
        return true;
    }
    if (isdigit((unsigned char)s[pos])) {
        size_t dstart = pos;
        while (pos < len && isdigit((unsigned char)s[pos]) && pos - dstart < 6) {
            pos++;
        }
        if (pos - dstart == 0 || pos - dstart > 6 || pos >= len) {
            return false;
        }
        if (s[pos] != '.' && s[pos] != ')') {
            return false;
        }
        m->delim = s[pos++];
        if (pos < len && s[pos] != ' ' && s[pos] != '\t') {
            return false;
        }
        size_t dlen = pos - dstart - 1;
        if (dlen >= sizeof(m->digits)) {
            return false;
        }
        memcpy(m->digits, s + dstart, dlen);
        m->digits[dlen] = '\0';
        if (pos < len) {
            pos++;
        }
        m->ordered = true;
        m->content_off = pos;
        return true;
    }
    return false;
}

bool
coding_tui_markdown_priv_list_is_block_starter(const char* line,
                                               size_t      span,
                                               size_t      len,
                                               size_t      pos)
{
    const char* t = line + pos;
    size_t      tlen = len - pos;
    if (tlen >= 3 && memcmp(t, "```", 3) == 0) {
        return true;
    }
    size_t title_off = 0;
    size_t title_len = 0;
    if (coding_tui_markdown_priv_parse_heading(t, tlen, &title_off, &title_len) > 0) {
        return true;
    }
    if (tlen == 3 && (memcmp(t, "---", 3) == 0 || memcmp(t, "***", 3) == 0 ||
                      memcmp(t, "___", 3) == 0)) {
        return true;
    }
    if (tlen > 0 && t[0] == '>') {
        return true;
    }
    if (memchr(t, '|', tlen) != NULL) {
        const char* nl = memchr(line, '\n', span);
        if (nl) {
            const char* next = nl + 1;
            const char* next_nl = strchr(next, '\n');
            size_t      next_len = next_nl ? (size_t)(next_nl - next) : strlen(next);
            next_len = coding_tui_markdown_priv_list_trim_cr(next, next_len);
            if (coding_tui_markdown_priv_is_table_sep_line(next, next_len)) {
                return true;
            }
        }
    }
    return false;
}

void
coding_tui_markdown_priv_list_format_slice(const char*        s,
                                           size_t             len,
                                           sbuf_t*            out,
                                           const tui_theme_t* th)
{
    if (len == 0) {
        return;
    }
    char* tmp = (char*)malloc(len + 1);
    if (!tmp) {
        return;
    }
    memcpy(tmp, s, len);
    tmp[len] = '\0';
    coding_tui_markdown_priv_format_inline(tmp, out, th, NULL);
    free(tmp);
}

void
coding_tui_markdown_priv_list_build_prefix(const md_list_marker_t* m,
                                           int                     depth,
                                           char*                   pfx,
                                           size_t                  pfx_sz)
{
    sbuf_t b = {0};
    sb_append(&b, "  ");
    for (int d = 0; d < depth; d++) {
        sb_append(&b, "  ");
    }
    if (m->ordered) {
        char tmp[16];
        snprintf(tmp, sizeof(tmp), "%s%c ", m->digits, m->delim);
        sb_append(&b, tmp);
    } else if (m->task) {
        sb_append(&b, m->task_state == ' ' ? "☐ " : "☑ ");
    } else {
        sb_append(&b, "• ");
    }
    size_t len = b.len;
    if (len >= pfx_sz) {
        len = pfx_sz - 1;
    }
    memcpy(pfx, b.data ? b.data : "", len);
    pfx[len] = '\0';
    sb_free(&b);
}

void
coding_tui_markdown_priv_list_make_cont_prefix(const char* pfx, char* cpfx, size_t cpfx_sz)
{
    int w = coding_tui_markdown_priv_visible_width(pfx);
    if (w < 0) {
        w = 0;
    }
    if ((size_t)w >= cpfx_sz) {
        w = (int)cpfx_sz - 1;
    }
    memset(cpfx, ' ', (size_t)w);
    cpfx[w] = '\0';
}

#include "cli/tui/coding_tui_markdown_priv.h"

#include <ctype.h>
#include <string.h>

static void
append_base_style(sbuf_t* out, const char* base)
{
    if (base && base[0]) {
        sb_append(out, base);
    }
}

void
coding_tui_markdown_priv_format_inline(const char*        src,
                                       sbuf_t*            out,
                                       const tui_theme_t* th,
                                       const char*        base_style)
{
    if (!src) {
        src = "";
    }
    if (!out) {
        return;
    }
    const char* base = (base_style && base_style[0]) ? base_style : NULL;
    size_t      len = strlen(src);
    size_t      i = 0;
    if (base) {
        sb_append(out, base);
    }
    while (i < len) {
        if (src[i] == '`') {
            const char* close = strchr(src + i + 1, '`');
            if (close && close > src + i + 1) {
                sb_append(out, th->code_key);
                sb_append_n(out, src + i + 1, (size_t)(close - (src + i + 1)));
                sb_append(out, ANSI_RESET);
                append_base_style(out, base);
                i = (size_t)(close - src) + 1;
                continue;
            }
        }
        if (i + 1 < len && src[i] == '*' && src[i + 1] == '*') {
            const char* close = strstr(src + i + 2, "**");
            if (close && close > src + i + 2) {
                sb_append(out, ANSI_BOLD);
                sb_append_n(out, src + i + 2, (size_t)(close - (src + i + 2)));
                sb_append(out, ANSI_RESET);
                append_base_style(out, base);
                i = (size_t)(close - src) + 2;
                continue;
            }
        }
        if (i + 1 < len && src[i] == '~' && src[i + 1] == '~') {
            const char* close = strstr(src + i + 2, "~~");
            if (close && close > src + i + 2) {
                sb_append(out, "\x1b[9m");
                sb_append_n(out, src + i + 2, (size_t)(close - (src + i + 2)));
                sb_append(out, ANSI_RESET);
                append_base_style(out, base);
                i = (size_t)(close - src) + 2;
                continue;
            }
        }
        if (src[i] == '*' && i + 1 < len && !isspace((unsigned char)src[i + 1])) {
            const char* close = strchr(src + i + 1, '*');
            if (close && close > src + i + 1 && !isspace((unsigned char)close[-1])) {
                sb_append(out, "\x1b[3m");
                sb_append_n(out, src + i + 1, (size_t)(close - (src + i + 1)));
                sb_append(out, ANSI_RESET);
                append_base_style(out, base);
                i = (size_t)(close - src) + 1;
                continue;
            }
        }
        if (src[i] == '[') {
            const char* rb = strchr(src + i + 1, ']');
            if (rb && rb > src + i + 1 && rb[1] == '(') {
                const char* rp = strchr(rb + 2, ')');
                if (rp && rp > rb + 2) {
                    sb_append(out, th->accent_bold);
                    sb_append_n(out, src + i + 1, (size_t)(rb - (src + i + 1)));
                    sb_append(out, ANSI_RESET);
                    append_base_style(out, base);
                    sb_append(out, th->muted);
                    sb_append(out, " (");
                    sb_append_n(out, rb + 2, (size_t)(rp - (rb + 2)));
                    sb_append(out, ")" ANSI_RESET);
                    append_base_style(out, base);
                    i = (size_t)(rp - src) + 1;
                    continue;
                }
            }
        }
        size_t next = utf8_next_char(src, len, i, NULL);
        sb_append_n(out, src + i, next - i);
        i = next;
    }
    if (base) {
        sb_append(out, ANSI_RESET);
    }
}

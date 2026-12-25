#include "cli/tui/coding_tui_markdown_inline_priv.h"

#include <ctype.h>
#include <string.h>

static bool
is_escapable(unsigned char c)
{
    return strchr("\\`*_{}[]()#+-.!~<>|", (int)c) != NULL;
}

static size_t
skip_backtick_span(const char* src, size_t from, size_t end, size_t ticks)
{
    size_t i = from;
    while (i < end) {
        if (src[i] != '`') {
            i++;
            continue;
        }
        size_t run = 0;
        while (i + run < end && src[i + run] == '`') {
            run++;
        }
        if (run == ticks) {
            return i + run;
        }
        i += run;
    }
    return 0;
}

static size_t
find_emph_close(const char* src,
                size_t      from,
                size_t      end,
                char        ch,
                size_t      need,
                bool        underscore,
                size_t*     out_start)
{
    size_t i = from;
    while (i < end) {
        if (src[i] == '\\' && i + 1 < end) {
            i += 2;
            continue;
        }
        if (src[i] == '`') {
            size_t ticks = 0;
            while (i + ticks < end && src[i + ticks] == '`') ticks++;
            size_t after = skip_backtick_span(src, i + ticks, end, ticks);
            i = after ? after : i + ticks;
            continue;
        }
        if (src[i] != ch) {
            i++;
            continue;
        }
        size_t run = 0;
        while (i + run < end && src[i + run] == ch) run++;
        if (run == need) {
            bool ok = i > from && !isspace((unsigned char)src[i - 1]);
            if (underscore && i + run < end &&
                coding_tui_markdown_priv_inline_is_word((unsigned char)src[i + run])) {
                ok = false;
            }
            if (ok) {
                *out_start = i;
                return i + run;
            }
        }
        i += run;
    }
    return 0;
}

void
coding_tui_markdown_priv_inline_format_range(md_inline_ctx_t* ctx,
                                              const char*      src,
                                              size_t           start,
                                              size_t           end,
                                              md_style_t       style)
{
    size_t i = start;
    while (i < end) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\\' && i + 1 < end && is_escapable((unsigned char)src[i + 1])) {
            coding_tui_markdown_priv_inline_emit_plain(ctx, &style, src, i + 1, i + 2);
            i += 2;
            continue;
        }
        if (c == '`') {
            size_t ticks = 0;
            while (i + ticks < end && src[i + ticks] == '`') ticks++;
            size_t after_open = i + ticks;
            size_t after_close = skip_backtick_span(src, after_open, end, ticks);
            if (after_close) {
                md_style_t code = style;
                code.fg = MD_FG_CODE;
                coding_tui_markdown_priv_inline_emit_plain(ctx, &code, src, after_open, after_close - ticks);
                i = after_close;
                continue;
            }
            coding_tui_markdown_priv_inline_emit_plain(ctx, &style, src, i, after_open);
            i = after_open;
            continue;
        }
        if (c == '!' && i + 1 < end && src[i + 1] == '[') {
            size_t next = coding_tui_markdown_priv_inline_format_link(ctx, src, i, end, style, true);
            if (next) {
                i = next;
                continue;
            }
        }
        if (c == '[') {
            size_t next = coding_tui_markdown_priv_inline_format_link(ctx, src, i, end, style, false);
            if (next) {
                i = next;
                continue;
            }
        }
        if (c == '<' && i + 1 < end && coding_tui_markdown_priv_inline_url_has_scheme(src, i + 1, end)) {
            size_t j = i + 1;
            while (j < end && src[j] != '>' && src[j] > 0x20 && src[j] != 0x7f) j++;
            if (j < end && src[j] == '>' &&
                coding_tui_markdown_priv_inline_url_range_safe(src, i + 1, j)) {
                coding_tui_markdown_priv_inline_emit_autolink(ctx, &style, src, i + 1, j);
                i = j + 1;
                continue;
            }
        }
        if ((c == 'h' || c == 'H') && coding_tui_markdown_priv_inline_url_has_scheme(src, i, end)) {
            bool boundary = i == start ||
                            (!coding_tui_markdown_priv_inline_is_word((unsigned char)src[i - 1]) &&
                             src[i - 1] != '/');
            if (boundary) {
                size_t j = i;
                while (j < end && src[j] > 0x20 && src[j] != 0x7f && src[j] != '<' &&
                       src[j] != '>' && src[j] != '"') {
                    j++;
                }
                while (j > i && strchr(".,;:!?", src[j - 1]) != NULL) j--;
                while (j > i && src[j - 1] == ')') {
                    int opens = 0, closes = 0;
                    for (size_t k = i; k < j; k++) {
                        if (src[k] == '(') opens++;
                        else if (src[k] == ')') closes++;
                    }
                    if (closes > opens) j--;
                    else break;
                }
                if (j > i && coding_tui_markdown_priv_inline_url_range_safe(src, i, j)) {
                    coding_tui_markdown_priv_inline_emit_autolink(ctx, &style, src, i, j);
                    i = j;
                    continue;
                }
            }
        }
        if (c == '*' || c == '_' || c == '~') {
            char ch = (char)c;
            size_t run = 0;
            while (i + run < end && src[i + run] == ch) run++;
            size_t need = 0;
            if (ch == '~') {
                if (run == 2) need = 2;
            } else if (run >= 3) {
                need = 3;
            } else {
                need = run;
            }
            bool ok = need > 0 && i + run < end && !isspace((unsigned char)src[i + run]);
            if (ok && ch == '_' && i > start &&
                coding_tui_markdown_priv_inline_is_word((unsigned char)src[i - 1])) {
                ok = false;
            }
            if (ok) {
                size_t close_start = 0;
                size_t after_close = find_emph_close(src, i + run, end, ch, need, ch == '_', &close_start);
                if (after_close) {
                    md_style_t inner = style;
                    if (need == 1) {
                        inner.italic = true;
                    } else if (need == 2) {
                        if (ch == '~') inner.strike = true;
                        else inner.bold = true;
                    } else {
                        inner.bold = true;
                        inner.italic = true;
                    }
                    coding_tui_markdown_priv_inline_format_range(ctx, src, i + run, close_start, inner);
                    i = after_close;
                    continue;
                }
            }
            coding_tui_markdown_priv_inline_emit_plain(ctx, &style, src, i, i + run);
            i += run;
            continue;
        }
        int    w = 0;
        size_t next = utf8_next_char(src, end, i, &w);
        if (next <= i) next = i + 1;
        coding_tui_markdown_priv_inline_emit_plain(ctx, &style, src, i, next);
        i = next;
    }
}

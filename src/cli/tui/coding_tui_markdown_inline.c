#include "cli/tui/coding_tui_markdown_priv.h"
#include "cli/tui/coding_tui_markdown_inline_priv.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static bool
style_eq(const md_style_t* a, const md_style_t* b)
{
    return a->bold == b->bold && a->italic == b->italic && a->strike == b->strike &&
           a->fg == b->fg && a->base == b->base;
}

static bool
style_nonzero(const md_style_t* s)
{
    return s->bold || s->italic || s->strike || s->fg != MD_FG_NONE || (s->base && s->base[0]);
}

void
coding_tui_markdown_priv_inline_emit_style(md_inline_ctx_t* ctx, const md_style_t* st)
{
    if (style_eq(&ctx->cur, st)) {
        return;
    }
    sb_append(ctx->out, ANSI_RESET);
    if (st->base && st->base[0]) {
        sb_append(ctx->out, st->base);
    }
    switch (st->fg) {
    case MD_FG_CODE:
        sb_append(ctx->out, ctx->th->code_key);
        break;
    case MD_FG_LABEL:
        sb_append(ctx->out, ctx->th->accent_bold);
        break;
    case MD_FG_MUTED:
        sb_append(ctx->out, ctx->th->muted);
        break;
    default:
        break;
    }
    if (st->bold) {
        sb_append(ctx->out, ANSI_BOLD);
    }
    if (st->italic) {
        sb_append(ctx->out, "\x1b[3m");
    }
    if (st->strike) {
        sb_append(ctx->out, "\x1b[9m");
    }
    ctx->cur = *st;
}

void
coding_tui_markdown_priv_inline_emit_plain(md_inline_ctx_t* ctx,
                                             const md_style_t* st,
                                             const char*       src,
                                             size_t            start,
                                             size_t            end)
{
    coding_tui_markdown_priv_inline_emit_style(ctx, st);
    size_t i = start;
    while (i < end) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20 || c == 0x7f) {
            i++;
            continue;
        }
        int    w = 0;
        size_t next = utf8_next_char(src, end, i, &w);
        if (next <= i) {
            next = i + 1;
        }
        sb_append_n(ctx->out, src + i, next - i);
        i = next;
    }
}

bool
coding_tui_markdown_priv_inline_is_word(unsigned char c)
{
    return isalnum(c) || c >= 0x80;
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
    md_style_t style = {.base = (base_style && base_style[0]) ? base_style : NULL};
    md_inline_ctx_t ctx = {
        .th = th ? th : tui_theme_get(NULL),
        .out = out,
    };
    ctx.cur = style;
    if (style.base) {
        sb_append(out, style.base);
    }
    coding_tui_markdown_priv_inline_format_range(&ctx, src, 0, strlen(src), style);
    if (style_nonzero(&ctx.cur)) {
        sb_append(out, ANSI_RESET);
    }
}

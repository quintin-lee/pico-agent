#include "cli/tui/coding_tui_markdown_inline_priv.h"

#include <ctype.h>
#include <string.h>

typedef struct {
    size_t close_idx;
    size_t label_start;
    size_t label_end;
    size_t dest_start;
    size_t dest_end;
} md_link_parts_t;

bool
coding_tui_markdown_priv_inline_url_has_scheme(const char* src, size_t start, size_t end)
{
    if (end < start + 8 || end - start < 8) {
        return false;
    }
    if (tolower((unsigned char)src[start]) != 'h' || tolower((unsigned char)src[start + 1]) != 't' ||
        tolower((unsigned char)src[start + 2]) != 't' || tolower((unsigned char)src[start + 3]) != 'p') {
        return false;
    }
    size_t p = start + 4;
    if (p < end && tolower((unsigned char)src[p]) == 's') {
        p++;
    }
    return p + 4 <= end && memcmp(src + p, "://", 3) == 0;
}

bool
coding_tui_markdown_priv_inline_url_range_safe(const char* src, size_t start, size_t end)
{
    if (!coding_tui_markdown_priv_inline_url_has_scheme(src, start, end)) {
        return false;
    }
    for (size_t i = start; i < end; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c <= 0x20 || c == 0x7f || c == 0x1b || c == 0x07) {
            return false;
        }
    }
    return true;
}

static bool
parse_link_parts(const char* src, size_t open, size_t end, md_link_parts_t* out)
{
    int    depth = 1;
    size_t rb = 0;
    for (size_t i = open + 1; i < end; i++) {
        if (src[i] == '\\' && i + 1 < end) {
            i++;
            continue;
        }
        if (src[i] == '[') {
            depth++;
        } else if (src[i] == ']') {
            depth--;
            if (depth == 0) {
                rb = i;
                break;
            }
        }
    }
    if (!rb || rb + 1 >= end || src[rb + 1] != '(') {
        return false;
    }
    int    paren = 1;
    size_t rp = 0;
    for (size_t i = rb + 2; i < end; i++) {
        if (src[i] == '\\' && i + 1 < end) {
            i++;
            continue;
        }
        if (src[i] == '(') {
            paren++;
        } else if (src[i] == ')') {
            paren--;
            if (paren == 0) {
                rp = i;
                break;
            }
        }
    }
    if (!rp) {
        return false;
    }
    size_t ds = rb + 2;
    size_t de = rp;
    while (ds < de && isspace((unsigned char)src[ds])) ds++;
    while (de > ds && isspace((unsigned char)src[de - 1])) de--;
    if (ds + 1 < de && src[ds] == '<' && src[de - 1] == '>') {
        ds++;
        de--;
    }
    out->close_idx = rp + 1;
    out->label_start = open + 1;
    out->label_end = rb;
    out->dest_start = ds;
    out->dest_end = de;
    return true;
}

static void
emit_osc_open_range(md_inline_ctx_t* ctx, const char* src, size_t start, size_t end)
{
    sb_append(ctx->out, "\x1b]8;;");
    sb_append_n(ctx->out, src + start, end - start);
    sb_append(ctx->out, "\x1b\\");
}

static void
emit_link_suffix(md_inline_ctx_t* ctx, const md_style_t* outer, const char* url, size_t url_len)
{
    md_style_t suf = {.base = outer->base, .fg = MD_FG_MUTED};
    coding_tui_markdown_priv_inline_emit_style(ctx, &suf);
    sb_append(ctx->out, " (");
    coding_tui_markdown_priv_inline_emit_plain(ctx, &suf, url, 0, url_len);
    sb_append(ctx->out, ")");
}

void
coding_tui_markdown_priv_inline_emit_autolink(md_inline_ctx_t*  ctx,
                                              const md_style_t* style,
                                              const char*       src,
                                              size_t            start,
                                              size_t            end)
{
    emit_osc_open_range(ctx, src, start, end);
    md_style_t st = *style;
    st.fg = MD_FG_LABEL;
    coding_tui_markdown_priv_inline_emit_style(ctx, &st);
    coding_tui_markdown_priv_inline_emit_plain(ctx, &st, src, start, end);
    coding_tui_markdown_priv_append_osc8_close(ctx->out);
}

size_t
coding_tui_markdown_priv_inline_format_link(md_inline_ctx_t*  ctx,
                                            const char*       src,
                                            size_t            pos,
                                            size_t            end,
                                            md_style_t        style,
                                            bool              image)
{
    size_t open = image ? pos + 1 : pos;
    md_link_parts_t parts = {0};
    if (!parse_link_parts(src, open, end, &parts)) {
        return 0;
    }
    bool safe = coding_tui_markdown_priv_inline_url_range_safe(src, parts.dest_start, parts.dest_end);
    if (safe) {
        emit_osc_open_range(ctx, src, parts.dest_start, parts.dest_end);
    }
    md_style_t label = style;
    label.fg = MD_FG_LABEL;
    if (image) {
        coding_tui_markdown_priv_inline_emit_style(ctx, &label);
        if (parts.label_end > parts.label_start) {
            sb_append(ctx->out, "[image: ");
            coding_tui_markdown_priv_inline_format_range(ctx, src, parts.label_start, parts.label_end, label);
            coding_tui_markdown_priv_inline_emit_style(ctx, &label);
            sb_append(ctx->out, "]");
        } else {
            sb_append(ctx->out, "[image]");
        }
    } else {
        coding_tui_markdown_priv_inline_format_range(ctx, src, parts.label_start, parts.label_end, label);
    }
    if (safe) {
        coding_tui_markdown_priv_append_osc8_close(ctx->out);
    }
    emit_link_suffix(ctx, &style, src + parts.dest_start, parts.dest_end - parts.dest_start);
    return parts.close_idx;
}

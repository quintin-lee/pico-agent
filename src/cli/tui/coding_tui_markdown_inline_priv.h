#pragma once

#include "cli/tui/coding_tui_markdown_priv.h"

typedef enum {
    MD_FG_NONE = 0,
    MD_FG_CODE,
    MD_FG_LABEL,
    MD_FG_MUTED
} md_fg_t;

typedef struct {
    bool        bold;
    bool        italic;
    bool        strike;
    md_fg_t     fg;
    const char* base;
} md_style_t;

typedef struct {
    const tui_theme_t* th;
    sbuf_t*            out;
    md_style_t         cur;
} md_inline_ctx_t;

void   coding_tui_markdown_priv_inline_emit_style(md_inline_ctx_t* ctx, const md_style_t* st);
void   coding_tui_markdown_priv_inline_emit_plain(md_inline_ctx_t* ctx,
                                                   const md_style_t* st,
                                                   const char*       src,
                                                   size_t            start,
                                                   size_t            end);
bool   coding_tui_markdown_priv_inline_is_word(unsigned char c);
bool   coding_tui_markdown_priv_inline_url_has_scheme(const char* src, size_t start, size_t end);
bool   coding_tui_markdown_priv_inline_url_range_safe(const char* src, size_t start, size_t end);
void   coding_tui_markdown_priv_inline_emit_autolink(md_inline_ctx_t*  ctx,
                                                      const md_style_t* style,
                                                      const char*       src,
                                                      size_t            start,
                                                      size_t            end);
void   coding_tui_markdown_priv_inline_format_range(md_inline_ctx_t* ctx,
                                                     const char*      src,
                                                     size_t           start,
                                                     size_t           end,
                                                     md_style_t       style);
size_t coding_tui_markdown_priv_inline_format_link(md_inline_ctx_t*  ctx,
                                                    const char*       src,
                                                    size_t            pos,
                                                    size_t            end,
                                                    md_style_t        style,
                                                    bool              image);

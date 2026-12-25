#pragma once

#include "cli/tui/coding_tui_priv.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char** lines;
    int    count;
    int    cap;
} md_wrap_result_t;

int    coding_tui_markdown_priv_visible_width(const char* s);
bool   coding_tui_markdown_priv_is_safe_url(const char* url);
void   coding_tui_markdown_priv_append_osc8_open(sbuf_t* out, const char* url);
void   coding_tui_markdown_priv_append_osc8_close(sbuf_t* out);
void   coding_tui_markdown_priv_wrap_styled(const char* src, int width, md_wrap_result_t* out);
void   coding_tui_markdown_priv_wrap_result_free(md_wrap_result_t* r);
size_t coding_tui_markdown_priv_render_quote(vlines_t*          vl,
                                             const char*        start,
                                             int                max_cols,
                                             const tui_theme_t* th);
size_t coding_tui_markdown_priv_render_list(vlines_t*          vl,
                                            const char*        start,
                                            int                max_cols,
                                            const tui_theme_t* th);
bool   coding_tui_markdown_priv_is_table_sep_line(const char* s, size_t len);
size_t coding_tui_markdown_priv_render_table(vlines_t*          vl,
                                             const char*        start,
                                             int                max_cols,
                                             const tui_theme_t* th);
void   coding_tui_markdown_priv_format_inline(const char*        src,
                                              sbuf_t*            out,
                                              const tui_theme_t* th,
                                              const char*        base_style);
int    coding_tui_markdown_priv_parse_heading(const char* line,
                                              size_t      len,
                                              size_t*     out_title_off,
                                              size_t*     out_title_len);
void   coding_tui_markdown_priv_render_heading(vlines_t*          vl,
                                               const char*        line,
                                               int                level,
                                               size_t             title_off,
                                               size_t             title_len,
                                               int                max_cols,
                                               const tui_theme_t* th);

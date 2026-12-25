#pragma once

#include "cli/tui/coding_tui_markdown_priv.h"

typedef struct {
    int    indent;
    bool   ordered;
    bool   task;
    char   task_state;
    char   digits[8];
    char   delim;
    size_t content_off;
} md_list_marker_t;

size_t coding_tui_markdown_priv_list_line_span(const char* s, size_t* out_len);
size_t coding_tui_markdown_priv_list_trim_cr(const char* s, size_t len);
bool   coding_tui_markdown_priv_list_is_blank(const char* s, size_t len);
int    coding_tui_markdown_priv_list_indent(const char* s, size_t len, size_t* out_pos);
bool   coding_tui_markdown_priv_list_parse_marker(const char* s, size_t len, md_list_marker_t* m);
bool   coding_tui_markdown_priv_list_is_block_starter(const char* line,
                                                       size_t      span,
                                                       size_t      len,
                                                       size_t      pos);
void   coding_tui_markdown_priv_list_format_slice(const char*        s,
                                                  size_t             len,
                                                  sbuf_t*            out,
                                                  const tui_theme_t* th);
void   coding_tui_markdown_priv_list_build_prefix(const md_list_marker_t* m,
                                                  int                     depth,
                                                  char*                   pfx,
                                                  size_t                  pfx_sz);
void   coding_tui_markdown_priv_list_make_cont_prefix(const char* pfx, char* cpfx, size_t cpfx_sz);

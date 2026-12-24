#pragma once

#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TM_PARSER_VERSION 1u
#define TM_MAX_SRC_BYTES  (32u * 1024u)
#define TM_MAX_LINES      300u
#define TM_MAX_NODES      64u
#define TM_MAX_EDGES      128u
#define TM_MAX_GROUPS     16u
#define TM_STREAM_THROTTLE_MS 120

/* ── Result helpers (coding_tui_mermaid_canvas.c) ─────────────────────── */

bool tm_push_line(tui_mermaid_result_t* out, const char* ansi_line, int max_cols);
bool tm_push_plain(tui_mermaid_result_t* out, const char* plain, const char* color, int max_cols);
void tm_clean_inline(const char* src, size_t len, char* dst, size_t cap);

/* ── Canvas (coding_tui_mermaid_canvas.c) ─────────────────────────────── */

typedef enum {
    TM_STYLE_NONE = 0,
    TM_STYLE_TEXT,
    TM_STYLE_BORDER,
    TM_STYLE_ACCENT,
    TM_STYLE_MUTED,
    TM_STYLE_EDGE
} tm_style_t;

typedef enum {
    TM_KIND_EMPTY = 0,
    TM_KIND_GROUP,
    TM_KIND_NODE,
    TM_KIND_EDGE,
    TM_KIND_LABEL
} tm_kind_t;

typedef struct {
    char     glyph[8];
    uint8_t  style;
    uint8_t  kind;
    uint8_t  cont;
    uint8_t  line_mask;
} tm_cell_t;

typedef struct {
    tm_cell_t* cells;
    int        w;
    int        h;
} tm_canvas_t;

bool mc_init(tm_canvas_t* c, int w, int h);
void mc_free(tm_canvas_t* c);
void mc_put(tm_canvas_t* c, int x, int y, const char* glyph, tm_style_t style, tm_kind_t kind);
void mc_put_ascii(tm_canvas_t* c, int x, int y, char ch, tm_style_t style, tm_kind_t kind);
void mc_draw_text(tm_canvas_t* c, int x, int y, const char* text, int max_w,
                  tm_style_t style, tm_kind_t kind, bool overwrite);
void mc_draw_box(tm_canvas_t* c, int x, int y, int w, int h, const char* title,
                 tm_style_t border_style, tm_style_t text_style, tm_kind_t kind, bool fill);
void mc_hline(tm_canvas_t* c, int x0, int x1, int y);
void mc_vline(tm_canvas_t* c, int x, int y0, int y1);
void mc_line_mask(tm_canvas_t* c, int x, int y, uint8_t mask);
void mc_put_edge_marker(tm_canvas_t* c, int x, int y, const char* glyph);
bool tm_canvas_emit(tm_canvas_t* c, const tui_theme_t* th, int max_cols, tui_mermaid_result_t* out);

/* ── Hash / cache (coding_tui_mermaid.c, coding_tui_mermaid_cache.c) ───── */

uint64_t tm_hash64(const void* data, size_t len);

typedef struct {
    uint64_t src_hash;
    uint64_t src_len;
    uint64_t cols;
    uint64_t theme_hash;
    uint64_t version;
} tm_cache_key_t;

bool tm_cache_lookup(const tm_cache_key_t* key, tui_mermaid_result_t* out);
void tm_cache_store(const tm_cache_key_t* key, const tui_mermaid_result_t* res);

/* ── Renderer entry points ────────────────────────────────────────────── */

bool tm_render_flow(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                    tui_mermaid_result_t* out);
bool tm_render_sequence(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                        tui_mermaid_result_t* out);
bool tm_render_class(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                     tui_mermaid_result_t* out);
bool tm_render_er(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                  tui_mermaid_result_t* out);
bool tm_render_state(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                     tui_mermaid_result_t* out);
bool tm_render_pie(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                   tui_mermaid_result_t* out);
bool tm_render_gantt(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                     tui_mermaid_result_t* out);
bool tm_render_journey(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                       tui_mermaid_result_t* out);
bool tm_render_timeline(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                        tui_mermaid_result_t* out);
bool tm_render_mindmap(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                       tui_mermaid_result_t* out);
bool tm_render_gitgraph(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                        tui_mermaid_result_t* out);
bool tm_render_quadrant(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                        tui_mermaid_result_t* out);

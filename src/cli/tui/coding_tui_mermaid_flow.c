#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"
#include "cli/tui/coding_tui_mermaid_flow.h"

#include <stdio.h>
#include <string.h>

static void
utf8_clip(char* s, int max_w)
{
    if (!s || max_w < 1) {
        if (s) s[0] = '\0';
        return;
    }
    size_t len = strlen(s);
    if (utf8_display_width(s, len) <= max_w) {
        return;
    }
    size_t pos = 0;
    int    used = 0;
    size_t last = 0;
    while (pos < len) {
        int    cw = 1;
        size_t next = utf8_next_char(s, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        if (cw < 0) cw = 0;
        if (used + cw > max_w - 1) {
            break;
        }
        used += cw;
        pos = next;
        last = pos;
    }
    s[last] = '\0';
    if (used + 1 <= max_w && last + 3 < len + 4) {
        memcpy(s + last, "…", 4);
    }
}

static void
decorate_node(tm_flow_node_t* n, int cap)
{
    char clean[TM_FLOW_LABEL];
    tm_clean_inline(n->label, strlen(n->label), clean, sizeof(clean));
    if (!clean[0]) {
        snprintf(clean, sizeof(clean), "%s", n->id);
    }
    char dec[192];
    switch (n->shape) {
    case 'b': snprintf(dec, sizeof(dec), "(%s)", clean); break;
    case 's': snprintf(dec, sizeof(dec), "([%s])", clean); break;
    case 'q': snprintf(dec, sizeof(dec), "[[%s]]", clean); break;
    case 'y': snprintf(dec, sizeof(dec), "[(%s)]", clean); break;
    case 'o': snprintf(dec, sizeof(dec), "((%s))", clean); break;
    case 'c': snprintf(dec, sizeof(dec), "(((%s)))", clean); break;
    case 'd': snprintf(dec, sizeof(dec), "{%s}", clean); break;
    case 'h': snprintf(dec, sizeof(dec), "{{%s}}", clean); break;
    case 'a': snprintf(dec, sizeof(dec), ">%s]", clean); break;
    default: snprintf(dec, sizeof(dec), "%s", clean); break;
    }
    utf8_clip(dec, cap);
    snprintf(n->label, sizeof(n->label), "%s", dec);
    int lw = utf8_display_width(n->label, strlen(n->label));
    n->w = lw + 4;
    if (n->w < 7) n->w = 7;
    n->h = 3;
}

static void
flow_dfs(tm_flow_graph_t* g, int u, int* color)
{
    color[u] = 1;
    for (int i = 0; i < g->edge_count; i++) {
        tm_flow_edge_t* e = &g->edges[i];
        if (e->from != u) {
            continue;
        }
        int v = e->to;
        if (v == u || color[v] == 1) {
            e->skip_rank = true;
        } else if (color[v] == 0) {
            flow_dfs(g, v, color);
        }
    }
    color[u] = 2;
}

static void
compute_ranks(tm_flow_graph_t* g, int* out_max_rank)
{
    int color[TM_MAX_NODES] = {0};
    for (int i = 0; i < g->node_count; i++) {
        if (color[i] == 0) {
            flow_dfs(g, i, color);
        }
    }
    for (int i = 0; i < g->node_count; i++) {
        g->nodes[i].rank = 0;
    }
    for (int iter = 0; iter < g->node_count; iter++) {
        bool changed = false;
        for (int i = 0; i < g->edge_count; i++) {
            tm_flow_edge_t* e = &g->edges[i];
            if (e->skip_rank) {
                continue;
            }
            int r = g->nodes[e->from].rank + 1;
            if (g->nodes[e->to].rank < r && r < g->node_count) {
                g->nodes[e->to].rank = r;
                changed = true;
            }
        }
        if (!changed) {
            break;
        }
    }
    int max_rank = 0;
    for (int i = 0; i < g->node_count; i++) {
        if (g->nodes[i].rank > max_rank) {
            max_rank = g->nodes[i].rank;
        }
    }
    *out_max_rank = max_rank;
}

static void
layout_vertical(tm_flow_graph_t* g, int max_rank, int avail)
{
    int max_row_w = 0;
    for (int r = 0; r <= max_rank; r++) {
        int row_w = 0;
        int cnt = 0;
        for (int i = 0; i < g->node_count; i++) {
            if (g->nodes[i].rank != r) continue;
            if (cnt > 0) row_w += 4;
            row_w += g->nodes[i].w;
            cnt++;
        }
        if (row_w > max_row_w) max_row_w = row_w;
    }
    int cw = max_row_w + 4;
    if (cw > avail) cw = avail;
    if (cw < 8) cw = 8;
    int cur_y = 2;
    for (int r = 0; r <= max_rank; r++) {
        int row_w = 0;
        int cnt = 0;
        for (int i = 0; i < g->node_count; i++) {
            if (g->nodes[i].rank != r) continue;
            if (cnt > 0) row_w += 4;
            row_w += g->nodes[i].w;
            cnt++;
        }
        if (cnt == 0) continue;
        int x = (cw - row_w) / 2;
        if (x < 0) x = 0;
        for (int i = 0; i < g->node_count; i++) {
            if (g->nodes[i].rank != r) continue;
            g->nodes[i].x = x;
            g->nodes[i].y = cur_y;
            x += g->nodes[i].w + 4;
        }
        cur_y += 7;
    }
    int ch = cur_y - 2;
    if (ch < 5) ch = 5;
    if (ch > 240) ch = 240;
    g->canvas_w = cw;
    g->canvas_h = ch;
    if (g->dir == TM_FLOW_BT) {
        for (int i = 0; i < g->node_count; i++) {
            g->nodes[i].y = ch - (g->nodes[i].y + g->nodes[i].h);
            if (g->nodes[i].y < 0) g->nodes[i].y = 0;
        }
    }
}

static void
layout_horizontal(tm_flow_graph_t* g, int max_rank, int avail)
{
    int col_w[TM_MAX_NODES] = {0};
    int col_h[TM_MAX_NODES] = {0};
    int col_cnt[TM_MAX_NODES] = {0};
    int max_col_h = 0;
    for (int i = 0; i < g->node_count; i++) {
        int r = g->nodes[i].rank;
        if (r <= max_rank) {
            if (g->nodes[i].w > col_w[r]) col_w[r] = g->nodes[i].w;
            col_cnt[r]++;
        }
    }
    for (int r = 0; r <= max_rank; r++) {
        if (col_cnt[r] > 0) {
            col_h[r] = col_cnt[r] * 3 + (col_cnt[r] - 1) * 2;
            if (col_h[r] > max_col_h) max_col_h = col_h[r];
        }
    }
    int ch = max_col_h + 4;
    if (ch < 5) ch = 5;
    if (ch > 240) ch = 240;
    int sum_w = 0;
    int active_cols = 0;
    for (int r = 0; r <= max_rank; r++) {
        if (col_cnt[r] > 0) {
            sum_w += col_w[r];
            active_cols++;
        }
    }
    int gap = 6;
    if (active_cols > 1) {
        while (gap > 1 && 2 + sum_w + gap * (active_cols - 1) > avail) {
            gap--;
        }
    }
    int cw = 2 + sum_w + gap * (active_cols > 0 ? active_cols - 1 : 0);
    if (cw > avail) cw = avail;
    if (cw < 8) cw = 8;
    int x = 2;
    int k[TM_MAX_NODES] = {0};
    for (int r = 0; r <= max_rank; r++) {
        if (col_cnt[r] == 0) continue;
        int y_start = (ch - col_h[r]) / 2;
        if (y_start < 1) y_start = 1;
        for (int i = 0; i < g->node_count; i++) {
            if (g->nodes[i].rank != r) continue;
            g->nodes[i].x = x + (col_w[r] - g->nodes[i].w) / 2;
            g->nodes[i].y = y_start + k[r] * 5;
            k[r]++;
        }
        x += col_w[r] + gap;
    }
    g->canvas_w = cw;
    g->canvas_h = ch;
    if (g->dir == TM_FLOW_RL) {
        for (int i = 0; i < g->node_count; i++) {
            g->nodes[i].x = cw - (g->nodes[i].x + g->nodes[i].w);
            if (g->nodes[i].x < 0) g->nodes[i].x = 0;
        }
    }
}

bool
tm_flow_layout(tm_flow_graph_t* g, int max_cols, const tui_theme_t* th,
               tui_mermaid_result_t* out)
{
    if (!g || g->node_count == 0 || g->overflow) {
        return false;
    }
    int avail = max_cols - 2;
    if (avail < 8) avail = 8;
    int lbl_cap = avail > 44 ? 28 : (avail > 24 ? 16 : 9);
    for (int i = 0; i < g->node_count; i++) {
        decorate_node(&g->nodes[i], lbl_cap);
        if (g->nodes[i].w > avail) {
            g->nodes[i].w = avail;
        }
    }
    int max_rank = 0;
    compute_ranks(g, &max_rank);
    if (g->dir == TM_FLOW_LR || g->dir == TM_FLOW_RL) {
        layout_horizontal(g, max_rank, avail);
    } else {
        layout_vertical(g, max_rank, avail);
    }
    return tm_flow_draw(g, max_cols, th, out);
}

bool
tm_render_flow(const char* src, size_t len, int max_cols, const tui_theme_t* th,
               tui_mermaid_result_t* out)
{
    tm_flow_graph_t g;
    bool            ok = false;
    tm_flow_parse(src, len, &g, &ok);
    if (!ok) {
        return false;
    }
    return tm_flow_layout(&g, max_cols, th, out);
}

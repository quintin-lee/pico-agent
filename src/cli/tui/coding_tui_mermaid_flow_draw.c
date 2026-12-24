#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"
#include "cli/tui/coding_tui_mermaid_flow.h"

#include <stdio.h>
#include <string.h>

static void
draw_groups(tm_canvas_t* c, const tm_flow_graph_t* g)
{
    for (int gi = 0; gi < g->group_count; gi++) {
        const tm_flow_group_t* grp = &g->groups[gi];
        if (grp->member_count == 0) {
            continue;
        }
        int min_x = c->w, min_y = c->h, max_x = -1, max_y = -1;
        for (int k = 0; k < grp->member_count; k++) {
            int ni = grp->members[k];
            if (ni < 0 || ni >= g->node_count) continue;
            const tm_flow_node_t* n = &g->nodes[ni];
            if (n->x < min_x) min_x = n->x;
            if (n->y < min_y) min_y = n->y;
            if (n->x + n->w - 1 > max_x) max_x = n->x + n->w - 1;
            if (n->y + n->h - 1 > max_y) max_y = n->y + n->h - 1;
        }
        if (max_x < 0 || max_y < 0) {
            continue;
        }
        int x0 = min_x - 2;
        int x1 = max_x + 2;
        int y0 = min_y - 1;
        int y1 = max_y + 1;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 >= c->w) x1 = c->w - 1;
        if (y1 >= c->h) y1 = c->h - 1;
        int w = x1 - x0 + 1;
        int h = y1 - y0 + 1;
        if (w < 4 || h < 3) {
            continue;
        }
        mc_draw_box(c, x0, y0, w, h, grp->title, TM_STYLE_MUTED, TM_STYLE_MUTED,
                    TM_KIND_GROUP, false);
    }
}

static void
draw_nodes(tm_canvas_t* c, const tm_flow_graph_t* g)
{
    for (int i = 0; i < g->node_count; i++) {
        const tm_flow_node_t* n = &g->nodes[i];
        if (n->w < 4) {
            continue;
        }
        mc_draw_box(c, n->x, n->y, n->w, n->h, NULL, TM_STYLE_ACCENT, TM_STYLE_TEXT,
                    TM_KIND_NODE, true);
        int lw = utf8_display_width(n->label, strlen(n->label));
        int tx = n->x + (n->w - lw) / 2;
        if (tx < n->x + 1) tx = n->x + 1;
        mc_draw_text(c, tx, n->y + 1, n->label, n->w - 2, TM_STYLE_TEXT,
                     TM_KIND_NODE, true);
    }
}

static void
draw_label(tm_canvas_t* c, const char* label, int x, int y)
{
    if (!label || !label[0] || y < 0 || y >= c->h) {
        return;
    }
    if (x < 0) x = 0;
    if (x >= c->w) return;
    char buf[TM_FLOW_EDGE_LBL + 4];
    snprintf(buf, sizeof(buf), " %s ", label);
    mc_draw_text(c, x, y, buf, c->w - x, TM_STYLE_MUTED, TM_KIND_LABEL, false);
}

static void
route_edge(tm_canvas_t* c, const tm_flow_graph_t* g, const tm_flow_edge_t* e, bool lines)
{
    if (e->invisible) {
        return;
    }
    const tm_flow_node_t* s = &g->nodes[e->from];
    const tm_flow_node_t* t = &g->nodes[e->to];
    bool lr = (g->dir == TM_FLOW_LR || g->dir == TM_FLOW_RL);
    if (lr) {
        if (s->rank == t->rank) {
            int cx = s->x + s->w / 2;
            if (s->y < t->y) {
                int sy = s->y + s->h;
                int ay = t->y - 1;
                if (lines) {
                    mc_vline(c, cx, sy, ay - 1);
                    mc_put_edge_marker(c, cx, ay, "▼");
                } else {
                    draw_label(c, e->label, cx + 2, ay);
                }
            } else if (t->y < s->y) {
                int sy = s->y - 1;
                int ay = t->y + t->h;
                if (lines) {
                    mc_vline(c, cx, ay + 1, sy);
                    mc_put_edge_marker(c, cx, ay, "▲");
                } else {
                    draw_label(c, e->label, cx + 2, ay);
                }
            }
            return;
        }
        int sy = s->y + 1;
        int ty = t->y + 1;
        if (t->x > s->x) {
            int sx = s->x + s->w;
            int ax = t->x - 1;
            int mid = s->x + s->w + 1;
            if (lines) {
                if (mid >= ax) {
                    mc_hline(c, sx, ax - 1, sy);
                    mc_put_edge_marker(c, ax, sy, "▶");
                } else {
                    mc_hline(c, sx, mid, sy);
                    mc_vline(c, mid, sy, ty);
                    mc_hline(c, mid, ax - 1, ty);
                    mc_put_edge_marker(c, ax, ty, "▶");
                }
            } else {
                draw_label(c, e->label, mid + 1, (sy + ty) / 2);
            }
        } else if (t->x < s->x) {
            int sx = s->x - 1;
            int ax = t->x + t->w;
            int mid = s->x - 2;
            if (mid < 0) mid = 0;
            if (lines) {
                if (mid <= ax) {
                    mc_hline(c, ax + 1, sx, sy);
                    mc_put_edge_marker(c, ax, sy, "◀");
                } else {
                    mc_hline(c, mid, sx, sy);
                    mc_vline(c, mid, sy, ty);
                    mc_hline(c, ax + 1, mid, ty);
                    mc_put_edge_marker(c, ax, ty, "◀");
                }
            } else {
                draw_label(c, e->label, ax + 2, (sy + ty) / 2);
            }
        }
        return;
    }
    if (s->y == t->y) {
        int row = s->y + 1;
        if (s->x < t->x) {
            int sx = s->x + s->w;
            int ax = t->x - 1;
            if (lines) {
                mc_hline(c, sx, ax - 1, row);
                mc_put_edge_marker(c, ax, row, "▶");
            } else {
                draw_label(c, e->label, sx + 1, row);
            }
        } else if (t->x < s->x) {
            int ax = t->x + t->w;
            int sx = s->x - 1;
            if (lines) {
                mc_hline(c, ax + 1, sx, row);
                mc_put_edge_marker(c, ax, row, "◀");
            } else {
                draw_label(c, e->label, ax + 2, row);
            }
        }
        return;
    }
    int sx = s->x + s->w / 2;
    int tx = t->x + t->w / 2;
    if (t->y > s->y) {
        int start_y = s->y + s->h;
        int ay = t->y - 1;
        int cy = start_y;
        if (lines) {
            if (cy >= ay) {
                mc_vline(c, sx, start_y, ay - 1);
                mc_put_edge_marker(c, sx, ay, "▼");
            } else {
                mc_vline(c, sx, start_y, cy);
                mc_hline(c, sx, tx, cy);
                mc_vline(c, tx, cy, ay - 1);
                mc_put_edge_marker(c, tx, ay, "▼");
            }
        } else {
            draw_label(c, e->label, (sx < tx ? sx : tx) + 1, cy);
        }
    } else {
        int start_y = s->y - 1;
        int ay = t->y + t->h;
        int cy = start_y;
        if (lines) {
            if (cy <= ay) {
                mc_vline(c, sx, ay + 1, start_y);
                mc_put_edge_marker(c, sx, ay, "▲");
            } else {
                mc_vline(c, sx, cy, start_y);
                mc_hline(c, sx, tx, cy);
                mc_vline(c, tx, ay + 1, cy);
                mc_put_edge_marker(c, tx, ay, "▲");
            }
        } else {
            draw_label(c, e->label, (sx < tx ? sx : tx) + 1, cy);
        }
    }
}

bool
tm_flow_draw(const tm_flow_graph_t* g, int max_cols, const tui_theme_t* th,
             tui_mermaid_result_t* out)
{
    if (!g || !th || !out || g->canvas_w < 4 || g->canvas_h < 3) {
        return false;
    }
    tm_canvas_t c;
    if (!mc_init(&c, g->canvas_w, g->canvas_h)) {
        return false;
    }
    draw_groups(&c, g);
    draw_nodes(&c, g);
    for (int i = 0; i < g->edge_count; i++) {
        route_edge(&c, g, &g->edges[i], true);
    }
    for (int i = 0; i < g->edge_count; i++) {
        route_edge(&c, g, &g->edges[i], false);
    }
    bool ok = tm_canvas_emit(&c, th, max_cols, out);
    mc_free(&c);
    return ok;
}

#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define UML_MAX_ENT 16
#define UML_MAX_REL 32
#define UML_MAX_ROWS 8

typedef struct {
    char name[48];
    char rows[UML_MAX_ROWS][80];
    int  nrows;
    int  x, y, w, h;
} uml_ent_t;

typedef struct {
    int  from;
    int  to;
    char label[96];
    char from_card[8];
    char to_card[8];
} uml_rel_t;

typedef struct {
    uml_ent_t ent[UML_MAX_ENT];
    int       ne;
    uml_rel_t rel[UML_MAX_REL];
    int       nr;
} uml_model_t;

static char*
uml_trim(char* s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    size_t l = strlen(s);
    while (l > 0 && isspace((unsigned char)s[l - 1])) s[--l] = '\0';
    return s;
}

static int
uml_find(uml_model_t* m, const char* name, bool create)
{
    for (int i = 0; i < m->ne; i++) {
        if (strcmp(m->ent[i].name, name) == 0) return i;
    }
    if (!create || m->ne >= UML_MAX_ENT) return -1;
    int i = m->ne++;
    memset(&m->ent[i], 0, sizeof(m->ent[i]));
    tm_clean_inline(name, strlen(name), m->ent[i].name, sizeof(m->ent[i].name));
    return m->ent[i].name[0] ? i : -1;
}

static void
uml_add_row(uml_ent_t* e, const char* text)
{
    if (e->nrows >= UML_MAX_ROWS) return;
    char clean[80];
    tm_clean_inline(text, strlen(text), clean, sizeof(clean));
    if (!clean[0]) return;
    snprintf(e->rows[e->nrows++], sizeof(e->rows[0]), "%s", clean);
}

static void
uml_add_rel(uml_model_t* m, int from, int to, const char* label,
            const char* from_card, const char* to_card)
{
    if (from < 0 || to < 0 || m->nr >= UML_MAX_REL) return;
    uml_rel_t* r = &m->rel[m->nr++];
    memset(r, 0, sizeof(*r));
    r->from = from;
    r->to = to;
    if (label) tm_clean_inline(label, strlen(label), r->label, sizeof(r->label));
    if (from_card) snprintf(r->from_card, sizeof(r->from_card), "%s", from_card);
    if (to_card) snprintf(r->to_card, sizeof(r->to_card), "%s", to_card);
}

/* ── Class diagram parser ─────────────────────────────────────────────── */

static bool
class_is_rel(const char* s)
{
    return strstr(s, "--") || strstr(s, "..") || strstr(s, "<|") || strstr(s, "|>");
}

static void
class_parse_line(uml_model_t* m, char* s, int* current)
{
    if (strncmp(s, "classDiagram", 12) == 0 || strncmp(s, "direction ", 10) == 0 ||
        strncmp(s, "classDef", 8) == 0 || strncmp(s, "style ", 6) == 0 ||
        strncmp(s, "cssClass", 8) == 0 || strcmp(s, "}") == 0) {
        if (strcmp(s, "}") == 0) *current = -1;
        return;
    }
    if (*current >= 0) {
        uml_add_row(&m->ent[*current], s);
        return;
    }
    if (strncmp(s, "class ", 6) == 0) {
        char* p = uml_trim(s + 6);
        char* brace = strchr(p, '{');
        if (brace) *brace = '\0';
        char* name = p;
        char* sp = name;
        while (*sp && !isspace((unsigned char)*sp)) sp++;
        *sp = '\0';
        int idx = uml_find(m, name, true);
        if (brace && idx >= 0) *current = idx;
        return;
    }
    if (class_is_rel(s)) {
        static const char* ops[] = {"<|--", "--|>", "<|..", "..|>", "*--", "--*",
                                    "o--", "--o", "<--", "-->", "<..", "..>", "--", ".."};
        char* op = NULL;
        size_t oplen = 0;
        for (size_t k = 0; k < sizeof(ops) / sizeof(ops[0]) && !op; k++) {
            op = strstr(s, ops[k]);
            if (op) oplen = strlen(ops[k]);
        }
        if (!op) return;
        *op = '\0';
        char* left = uml_trim(s);
        char* right = uml_trim(op + oplen);
        char* label = NULL;
        char* colon = strchr(right, ':');
        if (colon) {
            *colon = '\0';
            label = uml_trim(colon + 1);
        }
        right = uml_trim(right);
        char lname[48], rname[48];
        char* lsp = left;
        while (*lsp && !isspace((unsigned char)*lsp)) lsp++;
        *lsp = '\0';
        char* rsp = right;
        while (*rsp && !isspace((unsigned char)*rsp)) rsp++;
        *rsp = '\0';
        tm_clean_inline(left, strlen(left), lname, sizeof(lname));
        tm_clean_inline(right, strlen(right), rname, sizeof(rname));
        /* strip quotes that may wrap member names */
        for (char* q = lname; *q; q++) if (*q == '"') *q = ' ';
        for (char* q = rname; *q; q++) if (*q == '"') *q = ' ';
        int a = uml_find(m, lname, true);
        int b = uml_find(m, rname, true);
        uml_add_rel(m, a, b, label, NULL, NULL);
        return;
    }
    char* colon = strchr(s, ':');
    if (colon) {
        *colon = '\0';
        char* name = uml_trim(s);
        char* member = uml_trim(colon + 1);
        int idx = uml_find(m, name, true);
        if (idx >= 0) uml_add_row(&m->ent[idx], member);
    }
}

/* ── ER diagram parser ────────────────────────────────────────────────── */

static bool
er_card_token(const char* tok)
{
    if (!tok || !*tok) return false;
    for (const char* p = tok; *p; p++) {
        if (strchr("|o{}", *p) == NULL) return false;
    }
    return true;
}

static void
er_parse_line(uml_model_t* m, char* s, int* current)
{
    if (strncmp(s, "erDiagram", 9) == 0 || strncmp(s, "direction ", 10) == 0 ||
        strncmp(s, "classDef", 8) == 0 || strncmp(s, "style ", 6) == 0) {
        return;
    }
    if (*current >= 0) {
        if (strcmp(s, "}") == 0) {
            *current = -1;
        } else {
            uml_add_row(&m->ent[*current], s);
        }
        return;
    }
    char* dash = strstr(s, "--");
    size_t dlen = 2;
    if (!dash) {
        dash = strstr(s, "..");
    }
    if (!dash) {
        char* brace = strchr(s, '{');
        if (!brace) return;
        *brace = '\0';
        char* name = uml_trim(s);
        char* sp = name;
        while (*sp && !isspace((unsigned char)*sp)) sp++;
        *sp = '\0';
        int idx = uml_find(m, name, true);
        if (idx >= 0) *current = idx;
        return;
    }
    *dash = '\0';
    char* left = uml_trim(s);
    char* right = uml_trim(dash + dlen);
    char* label = NULL;
    char* colon = strchr(right, ':');
    if (colon) {
        *colon = '\0';
        label = uml_trim(colon + 1);
    }
    right = uml_trim(right);
    char lname[48], rname[48], lcard[8] = {0}, rcard[8] = {0};
    char* ltok = left;
    char* lnext = strchr(ltok, ' ');
    if (lnext) {
        *lnext = '\0';
        char* rest = uml_trim(lnext + 1);
        if (er_card_token(rest)) snprintf(lcard, sizeof(lcard), "%s", rest);
    }
    char* rtok = right;
    char* rnext = strchr(rtok, ' ');
    if (rnext) {
        *rnext = '\0';
        char* rest = uml_trim(rnext + 1);
        if (er_card_token(rtok)) {
            snprintf(rcard, sizeof(rcard), "%s", rtok);
            rtok = rest;
        }
    }
    tm_clean_inline(ltok, strlen(ltok), lname, sizeof(lname));
    tm_clean_inline(rtok, strlen(rtok), rname, sizeof(rname));
    int a = uml_find(m, lname, true);
    int b = uml_find(m, rname, true);
    uml_add_rel(m, a, b, label, lcard, rcard);
}

/* ── Shared grid renderer ─────────────────────────────────────────────── */

static void
uml_center(tm_canvas_t* c, int x0, int x1, int y, const char* text, int max_w,
           tm_style_t style, tm_kind_t kind)
{
    int w = utf8_display_width(text, strlen(text));
    if (w > max_w) w = max_w;
    int span = x1 - x0 + 1;
    if (span < 1) span = 1;
    int x = x0 + (span - w) / 2;
    if (x < x0) x = x0;
    mc_draw_text(c, x, y, text, max_w, style, kind, true);
}

static void
uml_rel_text(const uml_rel_t* r, char* out, size_t cap)
{
    if (r->from_card[0] && r->to_card[0]) {
        snprintf(out, cap, "%s %s %s", r->from_card, r->label, r->to_card);
    } else if (r->from_card[0]) {
        snprintf(out, cap, "%s %s", r->from_card, r->label);
    } else if (r->to_card[0]) {
        snprintf(out, cap, "%s %s", r->label, r->to_card);
    } else {
        snprintf(out, cap, "%s", r->label);
    }
}

static void
uml_draw_edges(tm_canvas_t* c, const uml_model_t* m, int avail, int gap_x)
{
    (void)avail;
    (void)gap_x;
    for (int i = 0; i < m->nr; i++) {
        const uml_rel_t* r = &m->rel[i];
        if (r->from < 0 || r->to < 0 || r->from == r->to) continue;
        const uml_ent_t* a = &m->ent[r->from];
        const uml_ent_t* b = &m->ent[r->to];
        char label[128];
        uml_rel_text(r, label, sizeof(label));
        int same_row = (a->y == b->y);
        if (same_row && a->x < b->x) {
            int y = a->y + a->h / 2;
            int x0 = a->x + a->w;
            int x1 = b->x - 1;
            if (x1 < x0) continue;
            mc_hline(c, x0, x1, y);
            mc_put_edge_marker(c, x1, y, "▶");
            if (label[0] && y > 0) {
                mc_draw_text(c, x0, y - 1, label, x1 - x0 + 1, TM_STYLE_MUTED, TM_KIND_LABEL, false);
            }
        } else if (same_row && a->x > b->x) {
            int y = a->y + a->h / 2;
            int x0 = b->x + b->w;
            int x1 = a->x - 1;
            if (x1 < x0) continue;
            mc_hline(c, x0, x1, y);
            mc_put_edge_marker(c, x0, y, "◀");
            if (label[0] && y > 0) {
                mc_draw_text(c, x0 + 1, y - 1, label, x1 - x0, TM_STYLE_MUTED, TM_KIND_LABEL, false);
            }
        } else if (!same_row) {
            int acx = a->x + a->w / 2;
            int bcx = b->x + b->w / 2;
            int below = b->y > a->y;
            int y0 = below ? a->y + a->h : a->y - 1;
            int y1 = below ? b->y - 1 : b->y + b->h;
            int ch = below ? a->y + a->h + 1 : a->y - 2;
            if (ch < 0) ch = 0;
            if (ch >= c->h) ch = c->h - 1;
            mc_vline(c, acx, y0, ch);
            mc_hline(c, acx, bcx, ch);
            mc_vline(c, bcx, ch, y1);
            mc_put_edge_marker(c, bcx, y1, below ? "▼" : "▲");
            int ly = below ? ch + 1 : ch + 1;
            if (ly >= 0 && ly < c->h && label[0]) {
                mc_draw_text(c, 1, ly, label, c->w - 2, TM_STYLE_MUTED, TM_KIND_LABEL, false);
            }
        }
    }
}

static void
uml_draw_ent(tm_canvas_t* c, const uml_ent_t* e)
{
    mc_draw_box(c, e->x, e->y, e->w, e->h, NULL, TM_STYLE_BORDER, TM_STYLE_TEXT,
                TM_KIND_NODE, true);
    uml_center(c, e->x + 1, e->x + e->w - 2, e->y + 1, e->name, e->w - 2,
               TM_STYLE_ACCENT, TM_KIND_NODE);
    if (e->nrows > 0) {
        int sy = e->y + 2;
        mc_put(c, e->x, sy, "├", TM_STYLE_BORDER, TM_KIND_NODE);
        mc_put(c, e->x + e->w - 1, sy, "┤", TM_STYLE_BORDER, TM_KIND_NODE);
        for (int x = e->x + 1; x < e->x + e->w - 1; x++) {
            mc_put(c, x, sy, "─", TM_STYLE_BORDER, TM_KIND_NODE);
        }
        for (int i = 0; i < e->nrows; i++) {
            mc_draw_text(c, e->x + 2, sy + 1 + i, e->rows[i], e->w - 4,
                         TM_STYLE_TEXT, TM_KIND_NODE, true);
        }
    }
}

static bool
uml_render_model(uml_model_t* m, int max_cols, const tui_theme_t* th, tui_mermaid_result_t* out)
{
    if (!m || m->ne == 0) return false;
    int avail = max_cols - 2;
    if (avail < 14) return false;
    int max_label = 0;
    for (int i = 0; i < m->nr; i++) {
        char lab[128];
        uml_rel_text(&m->rel[i], lab, sizeof(lab));
        int lw = utf8_display_width(lab, strlen(lab));
        if (lw > 20) lw = 20;
        if (lw > max_label) max_label = lw;
    }
    int gap_x = max_label + 2;
    if (gap_x < 4) gap_x = 4;
    if (gap_x > 24) gap_x = 24;
    int gap_y = 3;
    for (int i = 0; i < m->ne; i++) {
        uml_ent_t* e = &m->ent[i];
        int w = utf8_display_width(e->name, strlen(e->name));
        for (int r = 0; r < e->nrows; r++) {
            int rw = utf8_display_width(e->rows[r], strlen(e->rows[r]));
            if (rw > w) w = rw;
        }
        w += 4;
        if (w < 11) w = 11;
        if (w > 46) w = 46;
        e->w = w;
        e->h = 4 + e->nrows;
    }
    int maxcols = m->ne < 4 ? m->ne : 4;
    int cols = 0;
    int col_w[UML_MAX_ENT] = {0};
    for (int c = maxcols; c >= 1; c--) {
        memset(col_w, 0, sizeof(col_w));
        for (int i = 0; i < m->ne; i++) {
            int col = i % c;
            if (m->ent[i].w > col_w[col]) col_w[col] = m->ent[i].w;
        }
        int total = gap_x * (c - 1);
        for (int k = 0; k < c; k++) total += col_w[k];
        if (c == 1 || total + 2 <= avail) {
            cols = c;
            if (total + 2 > avail) {
                int cap = avail - 2;
                if (cap < 11) return false;
                col_w[0] = cap;
                total = cap;
            }
            break;
        }
    }
    if (cols < 1) return false;
    int rows = (m->ne + cols - 1) / cols;
    int row_h[UML_MAX_ENT] = {0};
    for (int i = 0; i < m->ne; i++) {
        int r = i / cols;
        if (m->ent[i].h > row_h[r]) row_h[r] = m->ent[i].h;
    }
    int total_w = gap_x * (cols - 1);
    for (int k = 0; k < cols; k++) total_w += col_w[k];
    int cw = total_w + 2;
    if (cw > avail) cw = avail;
    if (cw < 12) cw = 12;
    int total_h = 2 + (rows - 1) * gap_y;
    for (int r = 0; r < rows; r++) total_h += row_h[r];
    if (total_h > 240) return false;
    tm_canvas_t c;
    if (!mc_init(&c, cw, total_h)) return false;
    int y = 1;
    for (int r = 0; r < rows; r++) {
        int x = 1;
        for (int k = 0; k < cols; k++) {
            int i = r * cols + k;
            if (i >= m->ne) break;
            uml_ent_t* e = &m->ent[i];
            e->x = x;
            e->y = y;
            e->w = col_w[k];
            x += col_w[k] + gap_x;
        }
        y += row_h[r] + gap_y;
    }
    uml_draw_edges(&c, m, avail, gap_x);
    for (int i = 0; i < m->ne; i++) {
        uml_draw_ent(&c, &m->ent[i]);
    }
    bool ok = tm_canvas_emit(&c, th, max_cols, out);
    mc_free(&c);
    return ok;
}

static void
uml_split_lines(const char* src, size_t len, void (*fn)(uml_model_t*, char*, int*),
                uml_model_t* m)
{
    int current = -1;
    size_t pos = 0;
    while (pos < len) {
        size_t end = pos;
        while (end < len && src[end] != '\n') end++;
        size_t ll = end - pos;
        char line[512];
        if (ll >= sizeof(line)) ll = sizeof(line) - 1;
        memcpy(line, src + pos, ll);
        line[ll] = '\0';
        pos = end < len ? end + 1 : len;
        char* s = uml_trim(line);
        if (!*s || strncmp(s, "%%", 2) == 0) continue;
        fn(m, s, &current);
    }
}

bool
tm_render_class(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                tui_mermaid_result_t* out)
{
    if (!src) return false;
    uml_model_t m;
    memset(&m, 0, sizeof(m));
    uml_split_lines(src, len, class_parse_line, &m);
    return uml_render_model(&m, max_cols, th, out);
}

bool
tm_render_er(const char* src, size_t len, int max_cols, const tui_theme_t* th,
             tui_mermaid_result_t* out)
{
    if (!src) return false;
    uml_model_t m;
    memset(&m, 0, sizeof(m));
    uml_split_lines(src, len, er_parse_line, &m);
    return uml_render_model(&m, max_cols, th, out);
}

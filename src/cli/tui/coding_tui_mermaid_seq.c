#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define SEQ_MAX_PARTS 10
#define SEQ_MAX_MSGS  96

typedef struct {
    char id[32];
    char label[64];
} seq_part_t;

typedef struct {
    int  from;
    int  to;
    bool dotted;
    bool note;
    char label[120];
} seq_msg_t;

typedef struct {
    seq_part_t parts[SEQ_MAX_PARTS];
    int        np;
    seq_msg_t  msgs[SEQ_MAX_MSGS];
    int        nm;
} seq_model_t;

static char*
seq_trim(char* s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    size_t l = strlen(s);
    while (l > 0 && isspace((unsigned char)s[l - 1])) s[--l] = '\0';
    return s;
}

static int
seq_find_part(seq_model_t* m, const char* id)
{
    for (int i = 0; i < m->np; i++) {
        if (strcmp(m->parts[i].id, id) == 0) return i;
    }
    if (m->np >= SEQ_MAX_PARTS) return -1;
    int i = m->np++;
    memset(&m->parts[i], 0, sizeof(m->parts[i]));
    snprintf(m->parts[i].id, sizeof(m->parts[i].id), "%s", id);
    snprintf(m->parts[i].label, sizeof(m->parts[i].label), "%s", id);
    return i;
}

static bool
seq_arrow_end(const char* s, char* arrow, bool* dotted)
{
    static const char* ops[] = {"-->>", "->>", "-->", "->", "--x", "-x", "--)", "-)"};
    for (size_t k = 0; k < sizeof(ops) / sizeof(ops[0]); k++) {
        size_t l = strlen(ops[k]);
        if (strncmp(s, ops[k], l) == 0) {
            snprintf(arrow, 8, "%s", ops[k]);
            *dotted = ops[k][0] == '-' && ops[k][1] == '-';
            return true;
        }
    }
    return false;
}

static int
seq_add_msg(seq_model_t* m, char* left, char* right, const char* label, bool dotted, bool note)
{
    char lid[32], rid[32];
    tm_clean_inline(seq_trim(left), strlen(seq_trim(left)), lid, sizeof(lid));
    tm_clean_inline(seq_trim(right), strlen(seq_trim(right)), rid, sizeof(rid));
    if (!lid[0] || !rid[0]) return -1;
    int a = seq_find_part(m, lid);
    int b = seq_find_part(m, rid);
    if (a < 0 || b < 0 || m->nm >= SEQ_MAX_MSGS) return -1;
    seq_msg_t* msg = &m->msgs[m->nm++];
    memset(msg, 0, sizeof(*msg));
    msg->from = a;
    msg->to = b;
    msg->dotted = dotted;
    msg->note = note;
    tm_clean_inline(label ? label : "", label ? strlen(label) : 0, msg->label, sizeof(msg->label));
    return 0;
}

static bool
seq_parse(const char* src, size_t len, seq_model_t* m)
{
    memset(m, 0, sizeof(*m));
    size_t pos = 0;
    bool header = false;
    while (pos < len) {
        size_t end = pos;
        while (end < len && src[end] != '\n') end++;
        size_t ll = end - pos;
        char line[512];
        if (ll >= sizeof(line)) ll = sizeof(line) - 1;
        memcpy(line, src + pos, ll);
        line[ll] = '\0';
        pos = end < len ? end + 1 : len;
        char* s = seq_trim(line);
        if (!*s || strncmp(s, "%%", 2) == 0) continue;
        if (strncmp(s, "sequenceDiagram", 15) == 0) {
            header = true;
            continue;
        }
        if (!header) continue;
        if ((strncmp(s, "participant ", 12) == 0 || strncmp(s, "actor ", 6) == 0)) {
            char* p = s + (s[0] == 'a' ? 6 : 12);
            char* as = strstr(p, " as ");
            char* id = p;
            char* label = NULL;
            if (as) {
                *as = '\0';
                label = seq_trim(as + 4);
            }
            id = seq_trim(id);
            int idx = seq_find_part(m, id);
            if (idx < 0) return false;
            if (label && *label) {
                tm_clean_inline(label, strlen(label), m->parts[idx].label, sizeof(m->parts[idx].label));
            }
            continue;
        }
        if (strncmp(s, "Note ", 5) == 0) {
            char* colon = strchr(s, ':');
            if (!colon) continue;
            *colon = '\0';
            char* what = s + 5;
            char* of = strstr(what, " of ");
            char* over = strstr(what, " over ");
            char* ids = of ? of + 4 : (over ? over + 6 : NULL);
            if (!ids) continue;
            char* comma = strchr(ids, ',');
            char* right = ids;
            if (comma) {
                *comma = '\0';
                right = comma + 1;
            }
            seq_add_msg(m, ids, right, colon + 1, false, true);
            continue;
        }
        if (strncmp(s, "loop", 4) == 0 || strncmp(s, "alt", 3) == 0 ||
            strncmp(s, "opt", 3) == 0 || strncmp(s, "par", 3) == 0 ||
            strncmp(s, "else", 4) == 0 || strncmp(s, "end", 3) == 0 ||
            strncmp(s, "activate", 8) == 0 || strncmp(s, "deactivate", 10) == 0 ||
            strncmp(s, "autonumber", 10) == 0 || strncmp(s, "rect", 4) == 0 ||
            strncmp(s, "title", 5) == 0 || strncmp(s, "link", 4) == 0 ||
            strncmp(s, "click", 5) == 0 || strncmp(s, "classDef", 8) == 0) {
            continue;
        }
        char* colon = strchr(s, ':');
        char* arrow_at = NULL;
        char  arrow[8] = {0};
        bool  dotted = false;
        for (char* q = s; *q; q++) {
            if (seq_arrow_end(q, arrow, &dotted)) {
                arrow_at = q;
                break;
            }
        }
        if (!arrow_at) continue;
        char* left = s;
        *arrow_at = '\0';
        char* right = arrow_at + strlen(arrow);
        while (*right == '+' || *right == '-') right++;
        if (colon) *colon = '\0';
        if (seq_add_msg(m, left, right, colon ? colon + 1 : "", dotted, false) != 0) {
            return false;
        }
    }
    return header && m->np > 0;
}

static void
seq_center_text(tm_canvas_t* c, int x0, int x1, int y, const char* text, int max_w,
                tm_style_t style, tm_kind_t kind, bool overwrite)
{
    int w = utf8_display_width(text, strlen(text));
    if (w > max_w) w = max_w;
    int span = x1 - x0 + 1;
    if (span < 1) span = 1;
    int x = x0 + (span - w) / 2;
    if (x < x0) x = x0;
    mc_draw_text(c, x, y, text, max_w, style, kind, overwrite);
}

bool
tm_render_sequence(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                   tui_mermaid_result_t* out)
{
    seq_model_t m;
    if (!src || !seq_parse(src, len, &m)) return false;
    int avail = max_cols - 2;
    if (avail < 16) avail = 16;
    int col_w = avail / m.np;
    if (col_w > 20) col_w = 20;
    if (col_w < 10) return false;
    int cw = col_w * m.np;
    int ch = 3 + m.nm * 2 + 2;
    if (ch > 240) ch = 240;
    tm_canvas_t c;
    if (!mc_init(&c, cw, ch)) return false;
    int cx[SEQ_MAX_PARTS];
    for (int i = 0; i < m.np; i++) cx[i] = i * col_w + col_w / 2;
    for (int i = 0; i < m.np; i++) {
        int bw = col_w - 2;
        if (bw < 5) bw = 5;
        int x = cx[i] - bw / 2;
        mc_draw_box(&c, x, 0, bw, 3, NULL, TM_STYLE_BORDER, TM_STYLE_TEXT, TM_KIND_NODE, false);
        seq_center_text(&c, x + 1, x + bw - 2, 1, m.parts[i].label, bw - 2,
                        TM_STYLE_TEXT, TM_KIND_NODE, true);
    }
    for (int i = 0; i < m.np; i++) {
        for (int y = 3; y < ch - 1; y++) {
            mc_put(&c, cx[i], y, "│", TM_STYLE_BORDER, TM_KIND_EDGE);
        }
    }
    for (int i = 0; i < m.nm; i++) {
        seq_msg_t* msg = &m.msgs[i];
        int yl = 3 + i * 2;
        int yr = yl + 1;
        if (yl >= ch - 1) break;
        int a = msg->from, b = msg->to;
        if (a < 0 || b < 0 || a >= m.np || b >= m.np) continue;
        if (msg->note) {
            int lo = cx[a] < cx[b] ? cx[a] : cx[b];
            int hi = cx[a] > cx[b] ? cx[a] : cx[b];
            char txt[160];
            snprintf(txt, sizeof(txt), "✎ %s", msg->label);
            int maxw = hi - lo + col_w - 4;
            if (maxw < 8) maxw = col_w - 4;
            seq_center_text(&c, lo - col_w / 2 + 1, hi + col_w / 2 - 1, yl, txt, maxw,
                            TM_STYLE_MUTED, TM_KIND_LABEL, true);
            continue;
        }
        if (a == b) {
            int maxw = col_w - 4;
            seq_center_text(&c, cx[a], cx[a] + col_w - 1, yl, msg->label, maxw,
                            TM_STYLE_TEXT, TM_KIND_LABEL, false);
            mc_put(&c, cx[a] + 1, yr, "↺", TM_STYLE_EDGE, TM_KIND_EDGE);
            continue;
        }
        int lo = cx[a] < cx[b] ? cx[a] : cx[b];
        int hi = cx[a] > cx[b] ? cx[a] : cx[b];
        seq_center_text(&c, lo, hi, yl, msg->label, hi - lo - 2,
                        TM_STYLE_TEXT, TM_KIND_LABEL, false);
        const char* g = msg->dotted ? "┄" : "─";
        if (a < b) {
            for (int x = cx[a] + 1; x < cx[b]; x++) mc_put(&c, x, yr, g, TM_STYLE_EDGE, TM_KIND_EDGE);
            mc_put(&c, cx[b], yr, "▶", TM_STYLE_EDGE, TM_KIND_EDGE);
        } else {
            for (int x = cx[b] + 1; x < cx[a]; x++) mc_put(&c, x, yr, g, TM_STYLE_EDGE, TM_KIND_EDGE);
            mc_put(&c, cx[b], yr, "◀", TM_STYLE_EDGE, TM_KIND_EDGE);
        }
    }
    bool ok = tm_canvas_emit(&c, th, max_cols, out);
    mc_free(&c);
    return ok;
}

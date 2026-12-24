#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define QUAD_MAX_POINTS 24

typedef struct {
    char name[64];
    double x;
    double y;
} quad_point_t;

static char*
quad_trim(char* s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    size_t l = strlen(s);
    while (l > 0 && isspace((unsigned char)s[l - 1])) s[--l] = '\0';
    return s;
}

static void
quad_parse_axis(char* s, char* low, size_t low_cap, char* high, size_t high_cap)
{
    char* arrow = strstr(s, "-->");
    if (!arrow) {
        tm_clean_inline(s, strlen(s), low, low_cap);
        return;
    }
    *arrow = '\0';
    char a[96], b[96];
    tm_clean_inline(s, strlen(s), a, sizeof(a));
    tm_clean_inline(arrow + 3, strlen(arrow + 3), b, sizeof(b));
    snprintf(low, low_cap, "%.*s", (int)(low_cap - 1), a);
    snprintf(high, high_cap, "%.*s", (int)(high_cap - 1), b);
}

bool
tm_render_quadrant(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                   tui_mermaid_result_t* out)
{
    if (!src || len == 0) return false;
    char         title[96] = {0};
    char         x_low[64] = "Low", x_high[64] = "High";
    char         y_low[64] = "Low", y_high[64] = "High";
    char         qlabel[4][64] = {0};
    quad_point_t points[QUAD_MAX_POINTS];
    int          point_count = 0;
    size_t       pos = 0;
    bool         header = false;
    while (pos < len) {
        size_t end = pos;
        while (end < len && src[end] != '\n') end++;
        char   line[512];
        size_t ll = end - pos;
        if (ll >= sizeof(line)) ll = sizeof(line) - 1;
        memcpy(line, src + pos, ll);
        line[ll] = '\0';
        pos = end < len ? end + 1 : end;
        if (line[0] == '\r') line[0] = '\0';
        char* t = quad_trim(line);
        if (*t == '\0' || strncmp(t, "%%", 2) == 0) continue;
        if (!header) {
            header = true;
            if (strncasecmp(t, "quadrantChart", 13) == 0) continue;
        }
        if (strncasecmp(t, "title ", 6) == 0) {
            char clean[96];
            tm_clean_inline(t + 6, strlen(t + 6), clean, sizeof(clean));
            snprintf(title, sizeof(title), "%s", clean);
            continue;
        }
        if (strncasecmp(t, "x-axis", 6) == 0) {
            quad_parse_axis(t + 6, x_low, sizeof(x_low), x_high, sizeof(x_high));
            continue;
        }
        if (strncasecmp(t, "y-axis", 6) == 0) {
            quad_parse_axis(t + 6, y_low, sizeof(y_low), y_high, sizeof(y_high));
            continue;
        }
        if (strncasecmp(t, "quadrant-", 9) == 0 && t[9] >= '1' && t[9] <= '4') {
            int idx = t[9] - '1';
            char* val = t + 10;
            while (*val && isspace((unsigned char)*val)) val++;
            char clean[64];
            tm_clean_inline(val, strlen(val), clean, sizeof(clean));
            snprintf(qlabel[idx], sizeof(qlabel[idx]), "%s", clean);
            continue;
        }
        char* colon = strchr(t, ':');
        if (colon) {
            *colon = '\0';
            char*  name = quad_trim(t);
            char*  lb = strchr(colon + 1, '[');
            char*  rb = strchr(colon + 1, ']');
            if (name && *name && lb && rb && rb > lb && point_count < QUAD_MAX_POINTS) {
                double x = 0, y = 0;
                char   inside[96];
                size_t n = (size_t)(rb - lb - 1);
                if (n >= sizeof(inside)) n = sizeof(inside) - 1;
                memcpy(inside, lb + 1, n);
                inside[n] = '\0';
                if (sscanf(inside, "%lf , %lf", &x, &y) == 2 || sscanf(inside, "%lf,%lf", &x, &y) == 2) {
                    if (x < 0) x = 0;
                    if (x > 1) x = 1;
                    if (y < 0) y = 0;
                    if (y > 1) y = 1;
                    tm_clean_inline(name, strlen(name), points[point_count].name,
                                    sizeof(points[point_count].name));
                    points[point_count].x = x;
                    points[point_count].y = y;
                    point_count++;
                }
            }
        }
    }
    if (point_count == 0 && qlabel[0][0] == '\0') return false;
    if (title[0]) {
        tm_push_plain(out, title, th->accent_bold, max_cols);
    }
    int pw = max_cols - 6;
    if (pw > 46) pw = 46;
    if (pw < 18) pw = 18;
    int ph = 11;
    tm_canvas_t c = {0};
    if (!mc_init(&c, pw, ph)) return false;
    mc_draw_box(&c, 0, 0, pw, ph, NULL, TM_STYLE_BORDER, TM_STYLE_TEXT, TM_KIND_NODE, false);
    int mid_x = pw / 2;
    int mid_y = ph / 2;
    mc_hline(&c, 1, pw - 2, mid_y);
    mc_vline(&c, mid_x, 1, ph - 2);
    for (int i = 0; i < point_count; i++) {
        int px = 1 + (int)(points[i].x * (double)(pw - 3) + 0.5);
        int py = ph - 2 - (int)(points[i].y * (double)(ph - 3) + 0.5);
        char letter[2] = {(char)('A' + (i % 26)), '\0'};
        mc_put(&c, px, py, letter, TM_STYLE_ACCENT, TM_KIND_LABEL);
    }
    if (!tm_canvas_emit(&c, th, max_cols, out)) {
        mc_free(&c);
        return false;
    }
    mc_free(&c);
    char line[256];
    snprintf(line, sizeof(line), "Y: %s ↑ / %s ↓", y_high, y_low);
    tm_push_plain(out, line, th->muted, max_cols);
    snprintf(line, sizeof(line), "X: %s → %s", x_low, x_high);
    tm_push_plain(out, line, th->muted, max_cols);
    for (int i = 0; i < 4; i++) {
        if (!qlabel[i][0]) continue;
        snprintf(line, sizeof(line), "Q%d: %.63s", i + 1, qlabel[i]);
        tm_push_plain(out, line, th->muted, max_cols);
    }
    for (int i = 0; i < point_count; i++) {
        snprintf(line, sizeof(line), "%c  %.63s (%.1f, %.1f)", (char)('A' + (i % 26)),
                 points[i].name, points[i].x, points[i].y);
        tm_push_plain(out, line, th->text, max_cols);
    }
    return out->count > 0;
}

#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static char*
chart_trim(char* s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    size_t l = strlen(s);
    while (l > 0 && isspace((unsigned char)s[l - 1])) s[--l] = '\0';
    return s;
}

static void
chart_clip_label(const char* src, char* dst, size_t cap, int max_w)
{
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    char clean[160];
    tm_clean_inline(src, strlen(src), clean, sizeof(clean));
    char*  s = clean;
    size_t sl = strlen(s);
    if (sl >= 2 && s[0] == '"' && s[sl - 1] == '"') {
        s[sl - 1] = '\0';
        s++;
    }
    size_t len = strlen(s);
    size_t pos = 0;
    int    used = 0;
    size_t out = 0;
    while (pos < len && out + 1 < cap) {
        int    cw = 1;
        size_t next = utf8_next_char(s, len, pos, &cw);
        if (next <= pos) break;
        if (cw < 1) cw = 1;
        if (used + cw > max_w) {
            if (out + 4 < cap && max_w >= 2) {
                memcpy(dst + out, "…", 4);
                out += 3;
            }
            break;
        }
        if (out + (next - pos) >= cap) break;
        memcpy(dst + out, s + pos, next - pos);
        out += next - pos;
        used += cw;
        pos = next;
    }
    dst[out] = '\0';
}

/* ── Pie chart ────────────────────────────────────────────────────────── */

typedef struct {
    char   label[64];
    double value;
} pie_slice_t;

bool
tm_render_pie(const char* src, size_t len, int max_cols, const tui_theme_t* th,
              tui_mermaid_result_t* out)
{
    if (!src || len == 0) return false;
    char        title[96] = {0};
    pie_slice_t slices[12];
    int         ns = 0;
    double      total = 0;
    size_t      pos = 0;
    bool        header = false;
    while (pos < len) {
        size_t end = pos;
        while (end < len && src[end] != '\n') end++;
        size_t ll = end - pos;
        char line[512];
        if (ll >= sizeof(line)) ll = sizeof(line) - 1;
        memcpy(line, src + pos, ll);
        line[ll] = '\0';
        pos = end < len ? end + 1 : len;
        char* s = chart_trim(line);
        if (!*s || strncmp(s, "%%", 2) == 0) continue;
        if (strncmp(s, "pie", 3) == 0 && (s[3] == '\0' || isspace((unsigned char)s[3]))) {
            header = true;
            char* rest = chart_trim(s + 3);
            if (strncasecmp(rest, "title", 5) == 0 && isspace((unsigned char)rest[5])) {
                chart_clip_label(chart_trim(rest + 5), title, sizeof(title), 60);
            }
            continue;
        }
        if (!header) continue;
        if (strncmp(s, "title", 5) == 0 && isspace((unsigned char)s[5])) {
            chart_clip_label(chart_trim(s + 5), title, sizeof(title), 60);
            continue;
        }
        char* colon = strchr(s, ':');
        if (!colon || ns >= 12) continue;
        *colon = '\0';
        char* val = chart_trim(colon + 1);
        char* endp = NULL;
        double v = strtod(val, &endp);
        if (endp == val || v <= 0) continue;
        chart_clip_label(s, slices[ns].label, sizeof(slices[ns].label), 20);
        if (!slices[ns].label[0]) continue;
        slices[ns].value = v;
        total += v;
        ns++;
    }
    if (!header || ns == 0 || total <= 0) return false;
    int avail = max_cols - 2;
    if (avail < 16) avail = 16;
    if (title[0]) tm_push_plain(out, title, th->text_bold, max_cols);
    int maxlw = 0;
    for (int i = 0; i < ns; i++) {
        int w = utf8_display_width(slices[i].label, strlen(slices[i].label));
        if (w > maxlw) maxlw = w;
    }
    if (maxlw > 18) maxlw = 18;
    int bar_w = avail - maxlw - 18;
    if (bar_w > 28) bar_w = 28;
    if (bar_w < 4) bar_w = 4;
    const char* colors[] = {th->accent, th->info, th->success, th->warning, th->error, th->secondary};
    for (int i = 0; i < ns; i++) {
        double pct = slices[i].value * 100.0 / total;
        int    used = (int)(pct * bar_w / 100.0 + 0.5);
        if (used < 1) used = 1;
        if (used > bar_w) used = bar_w;
        int lw = utf8_display_width(slices[i].label, strlen(slices[i].label));
        sbuf_t b = {0};
        sb_append(&b, slices[i].label);
        for (int k = lw; k < maxlw; k++) sb_append(&b, " ");
        sb_append(&b, " ");
        const char* color = colors[i % 6];
        if (th->is_mono) color = th->accent;
        if (color) sb_append(&b, color);
        for (int k = 0; k < used; k++) sb_append(&b, "█");
        sb_append(&b, ANSI_RESET);
        for (int k = used; k < bar_w; k++) sb_append(&b, "·");
        sb_printf(&b, " %g (%.1f%%)", slices[i].value, pct);
        if (!tm_push_line(out, b.data ? b.data : "", max_cols)) {
            sb_free(&b);
            return false;
        }
        sb_free(&b);
    }
    return out->count > 0;
}


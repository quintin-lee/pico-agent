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

/* ── Journey ──────────────────────────────────────────────────────────── */

typedef struct {
    char section[48];
    char label[64];
    char actors[64];
    int  score;
} journey_item_t;

bool
tm_render_journey(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                  tui_mermaid_result_t* out)
{
    if (!src || len == 0) return false;
    char           title[96] = {0};
    char           section[48] = {0};
    journey_item_t items[48];
    int            ni = 0;
    size_t         pos = 0;
    bool           header = false;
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
        if (strncmp(s, "journey", 7) == 0) {
            header = true;
            continue;
        }
        if (!header) continue;
        if (strncmp(s, "title", 5) == 0 && isspace((unsigned char)s[5])) {
            chart_clip_label(chart_trim(s + 5), title, sizeof(title), 60);
            continue;
        }
        if (strncmp(s, "section", 7) == 0 && isspace((unsigned char)s[7])) {
            chart_clip_label(chart_trim(s + 7), section, sizeof(section), 40);
            continue;
        }
        char* c1 = strchr(s, ':');
        if (!c1 || ni >= 48) continue;
        *c1 = '\0';
        char* rest = chart_trim(c1 + 1);
        char* c2 = strchr(rest, ':');
        if (!c2) continue;
        *c2 = '\0';
        char* score_s = chart_trim(rest);
        int score = atoi(score_s);
        if (score < 0) score = 0;
        if (score > 5) score = 5;
        journey_item_t* it = &items[ni];
        memset(it, 0, sizeof(*it));
        snprintf(it->section, sizeof(it->section), "%s", section);
        chart_clip_label(s, it->label, sizeof(it->label), 24);
        if (!it->label[0]) continue;
        chart_clip_label(chart_trim(c2 + 1), it->actors, sizeof(it->actors), 30);
        it->score = score;
        ni++;
    }
    if (!header || ni == 0) return false;
    if (title[0]) tm_push_plain(out, title, th->text_bold, max_cols);
    int label_w = 0;
    for (int i = 0; i < ni; i++) {
        int w = utf8_display_width(items[i].label, strlen(items[i].label));
        if (w > label_w) label_w = w;
    }
    if (label_w > 20) label_w = 20;
    char last_section[48] = {0};
    for (int i = 0; i < ni; i++) {
        journey_item_t* it = &items[i];
        if (it->section[0] && strcmp(last_section, it->section) != 0) {
            sbuf_t sh = {0};
            sb_append(&sh, "▸ ");
            sb_append(&sh, it->section);
            if (!tm_push_plain(out, sh.data ? sh.data : "", th->accent_bold, max_cols)) {
                sb_free(&sh);
                return false;
            }
            sb_free(&sh);
            snprintf(last_section, sizeof(last_section), "%.47s", it->section);
        }
        int lw = utf8_display_width(it->label, strlen(it->label));
        const char* color = it->score >= 4 ? th->success : (it->score == 3 ? th->warning : th->error);
        if (it->score == 0) color = th->muted;
        if (th->is_mono) color = th->accent;
        sbuf_t b = {0};
        sb_append(&b, it->label);
        for (int k = lw; k < label_w; k++) sb_append(&b, " ");
        sb_append(&b, " ");
        if (color) sb_append(&b, color);
        sb_append(&b, "[");
        for (int k = 0; k < 5; k++) sb_append(&b, k < it->score ? "█" : "░");
        sb_append(&b, "]");
        sb_append(&b, ANSI_RESET);
        sb_printf(&b, " %d/5", it->score);
        if (it->actors[0]) {
            sb_append(&b, "  ");
            sb_append(&b, it->actors);
        }
        if (!tm_push_line(out, b.data ? b.data : "", max_cols)) {
            sb_free(&b);
            return false;
        }
        sb_free(&b);
    }
    return out->count > 0;
}


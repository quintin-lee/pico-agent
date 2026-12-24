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

/* ── Timeline ─────────────────────────────────────────────────────────── */

typedef struct {
    bool is_section;
    char left[64];
    char right[160];
} timeline_item_t;

bool
tm_render_timeline(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                   tui_mermaid_result_t* out)
{
    if (!src || len == 0) return false;
    char            title[96] = {0};
    timeline_item_t items[64];
    int             ni = 0;
    size_t          pos = 0;
    bool            header = false;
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
        if (strncmp(s, "timeline", 8) == 0) {
            header = true;
            continue;
        }
        if (!header || ni >= 64) continue;
        if (strncmp(s, "title", 5) == 0 && isspace((unsigned char)s[5])) {
            chart_clip_label(chart_trim(s + 5), title, sizeof(title), 60);
            continue;
        }
        if (strncmp(s, "section", 7) == 0 && isspace((unsigned char)s[7])) {
            timeline_item_t* it = &items[ni++];
            memset(it, 0, sizeof(*it));
            it->is_section = true;
            chart_clip_label(chart_trim(s + 7), it->left, sizeof(it->left), 48);
            continue;
        }
        if (strncmp(s, "accTitle", 8) == 0 || strncmp(s, "accDescr", 8) == 0) continue;
        timeline_item_t* it = &items[ni];
        memset(it, 0, sizeof(*it));
        char* colon = strchr(s, ':');
        if (colon) {
            *colon = '\0';
            chart_clip_label(s, it->left, sizeof(it->left), 28);
            chart_clip_label(chart_trim(colon + 1), it->right, sizeof(it->right), 120);
        } else {
            it->is_section = true;
            chart_clip_label(s, it->left, sizeof(it->left), 48);
        }
        if (!it->left[0] && !it->right[0]) continue;
        ni++;
    }
    if (!header || ni == 0) return false;
    if (title[0]) tm_push_plain(out, title, th->text_bold, max_cols);
    const char* border = th->border_dim ? th->border_dim : "";
    for (int i = 0; i < ni; i++) {
        timeline_item_t* it = &items[i];
        sbuf_t b = {0};
        if (it->is_section) {
            sb_append(&b, border);
            sb_append(&b, "├─ ");
            sb_append(&b, ANSI_RESET);
            if (th->accent_bold) sb_append(&b, th->accent_bold);
            sb_append(&b, it->left);
            sb_append(&b, ANSI_RESET);
        } else {
            sb_append(&b, border);
            sb_append(&b, "│  ");
            sb_append(&b, ANSI_RESET);
            if (th->text_bold) sb_append(&b, th->text_bold);
            sb_append(&b, it->left);
            sb_append(&b, ANSI_RESET);
            if (it->right[0]) {
                if (th->muted) sb_append(&b, th->muted);
                sb_append(&b, ": ");
                sb_append(&b, ANSI_RESET);
                sb_append(&b, it->right);
            }
        }
        if (!tm_push_line(out, b.data ? b.data : "", max_cols)) {
            sb_free(&b);
            return false;
        }
        sb_free(&b);
    }
    return out->count > 0;
}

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
    while (pos < len && *s) {
        int    cw = 1;
        size_t next = utf8_next_char(s, len, pos, &cw);
        if (next <= pos) break;
        if (max_w > 0 && used + cw > max_w) break;
        size_t need = next - pos;
        size_t cur = strlen(dst);
        if (cur + need + 1 >= cap) break;
        memcpy(dst + cur, s + pos, need);
        dst[cur + need] = '\0';
        used += cw;
        pos = next;
    }
}

/* ── Gantt ────────────────────────────────────────────────────────────── */

#define GANTT_MAX_TASKS 32

typedef struct {
    char name[64];
    char section[48];
    char id[24];
    char dep[24];
    long start;
    long end;
    long duration;
    bool has_start;
    bool milestone;
    bool done;
    bool crit;
    bool active;
} gantt_task_t;

static bool
gantt_date_days(const char* s, long* out)
{
    int y = 0, m = 0, d = 0;
    if (sscanf(s, "%d-%d-%d", &y, &m, &d) != 3 || m < 1 || m > 12 || d < 1 || d > 31) {
        return false;
    }
    if (m <= 2) {
        y--;
        m += 12;
    }
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (m - 3) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    *out = era * 146097L + (long)doe - 719468L;
    return true;
}

static long
gantt_parse_duration(const char* tok)
{
    char* endp = NULL;
    long v = strtol(tok, &endp, 10);
    if (endp == tok || v <= 0) return 0;
    char u = *endp ? *endp : 'd';
    if (u == 'w' || u == 'W') v *= 7;
    else if (u == 'M') v *= 30;
    return v > 0 ? v : 1;
}

bool
tm_render_gantt(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                tui_mermaid_result_t* out)
{
    if (!src || len == 0) return false;
    char         title[96] = {0};
    char         section[48] = {0};
    gantt_task_t tasks[GANTT_MAX_TASKS];
    int          nt = 0;
    size_t       pos = 0;
    bool         header = false;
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
        if (strncmp(s, "gantt", 5) == 0) {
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
        if (strncmp(s, "dateFormat", 10) == 0 || strncmp(s, "axisFormat", 10) == 0 ||
            strncmp(s, "tickInterval", 12) == 0 || strncmp(s, "excludes", 8) == 0 ||
            strncmp(s, "todayMarker", 11) == 0 || strncmp(s, "weekday", 7) == 0 ||
            strncmp(s, "accTitle", 8) == 0 || strncmp(s, "accDescr", 8) == 0) {
            continue;
        }
        char* colon = strchr(s, ':');
        if (!colon || nt >= GANTT_MAX_TASKS) continue;
        *colon = '\0';
        gantt_task_t* t = &tasks[nt];
        memset(t, 0, sizeof(*t));
        chart_clip_label(s, t->name, sizeof(t->name), 22);
        if (!t->name[0]) continue;
        snprintf(t->section, sizeof(t->section), "%s", section);
        char* meta = chart_trim(colon + 1);
        for (int ti = 0; ti < 8 && meta && *meta; ti++) {
            char* comma = strchr(meta, ',');
            if (comma) *comma = '\0';
            char* tok = chart_trim(meta);
            if (strcasecmp(tok, "done") == 0) t->done = true;
            else if (strcasecmp(tok, "active") == 0) t->active = true;
            else if (strcasecmp(tok, "crit") == 0) t->crit = true;
            else if (strcasecmp(tok, "milestone") == 0) t->milestone = true;
            else if (strncasecmp(tok, "after ", 6) == 0) {
                chart_clip_label(chart_trim(tok + 6), t->dep, sizeof(t->dep), 20);
            } else if (strchr(tok, '-') && isdigit((unsigned char)tok[0])) {
                long d;
                if (gantt_date_days(tok, &d)) {
                    t->start = d;
                    t->has_start = true;
                }
            } else if (isdigit((unsigned char)tok[0])) {
                long dur = gantt_parse_duration(tok);
                if (dur > 0) t->duration = dur;
            } else if (!t->id[0]) {
                chart_clip_label(tok, t->id, sizeof(t->id), 20);
            }
            if (!comma) break;
            meta = comma + 1;
        }
        if (t->duration <= 0) t->duration = t->milestone ? 0 : 1;
        nt++;
    }
    if (!header || nt == 0) return false;
    long prev_end = 0;
    bool have_prev = false;
    for (int i = 0; i < nt; i++) {
        gantt_task_t* t = &tasks[i];
        if (!t->has_start && t->dep[0]) {
            for (int j = 0; j < nt; j++) {
                if (strcmp(tasks[j].id, t->dep) == 0) {
                    t->start = tasks[j].end;
                    t->has_start = true;
                    break;
                }
            }
        }
        if (!t->has_start) t->start = have_prev ? prev_end : 0;
        t->end = t->start + (t->duration > 0 ? t->duration : 1);
        prev_end = t->end;
        have_prev = true;
    }
    long min_start = tasks[0].start, max_end = tasks[0].end;
    for (int i = 1; i < nt; i++) {
        if (tasks[i].start < min_start) min_start = tasks[i].start;
        if (tasks[i].end > max_end) max_end = tasks[i].end;
    }
    long span = max_end - min_start;
    if (span < 1) span = 1;
    int avail = max_cols - 2;
    if (avail < 16) avail = 16;
    if (title[0]) tm_push_plain(out, title, th->text_bold, max_cols);
    int label_w = 0;
    for (int i = 0; i < nt; i++) {
        int w = utf8_display_width(tasks[i].name, strlen(tasks[i].name));
        if (w > label_w) label_w = w;
    }
    if (label_w > 18) label_w = 18;
    int bar_w = avail - label_w - 4;
    if (bar_w > 42) bar_w = 42;
    if (bar_w < 6) bar_w = 6;
    char last_section[48] = {0};
    bool first = true;
    for (int i = 0; i < nt; i++) {
        gantt_task_t* t = &tasks[i];
        if (t->section[0] && (first || strcmp(last_section, t->section) != 0)) {
            sbuf_t sh = {0};
            sb_append(&sh, "▸ ");
            sb_append(&sh, t->section);
            if (!tm_push_plain(out, sh.data ? sh.data : "", th->accent_bold, max_cols)) {
                sb_free(&sh);
                return false;
            }
            sb_free(&sh);
            snprintf(last_section, sizeof(last_section), "%.47s", t->section);
        }
        first = false;
        int sl = (int)((t->start - min_start) * bar_w / span);
        int el = (int)((t->end - min_start) * bar_w / span);
        if (sl >= bar_w) sl = bar_w - 1;
        if (el <= sl) el = sl + 1;
        if (el > bar_w) el = bar_w;
        if (sl < 0) sl = 0;
        int lw = utf8_display_width(t->name, strlen(t->name));
        sbuf_t b = {0};
        sb_append(&b, t->name);
        for (int k = lw; k < label_w; k++) sb_append(&b, " ");
        const char* border = th->border_dim ? th->border_dim : "";
        const char* color = t->crit ? th->error : (t->done ? th->success : th->accent);
        if (th->is_mono) color = th->accent;
        sb_append(&b, border);
        sb_append(&b, " │");
        sb_append(&b, ANSI_RESET);
        for (int k = 0; k < sl; k++) sb_append(&b, " ");
        if (color) sb_append(&b, color);
        if (t->milestone) {
            sb_append(&b, "◆");
        } else {
            for (int k = sl; k < el; k++) sb_append(&b, "█");
        }
        sb_append(&b, ANSI_RESET);
        int tail = sl + 1;
        if (!t->milestone) tail = el;
        for (int k = tail; k < bar_w; k++) sb_append(&b, " ");
        sb_append(&b, border);
        sb_append(&b, "│");
        sb_append(&b, ANSI_RESET);
        if (!tm_push_line(out, b.data ? b.data : "", max_cols)) {
            sb_free(&b);
            return false;
        }
        sb_free(&b);
    }
    return out->count > 0;
}


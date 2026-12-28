#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool
tm_push_line(tui_mermaid_result_t* out, const char* ansi_line, int max_cols)
{
    if (!out || !ansi_line) {
        return false;
    }
    if (max_cols < 8) {
        max_cols = 8;
    }
    if (out->count >= TM_MAX_LINES) {
        return false;
    }
    sbuf_t b = {0};
    sb_append_n(&b, "  ", 2);
    int limit = max_cols - 2;
    int used = 0;
    size_t len = strlen(ansi_line);
    size_t pos = 0;
    bool saw_ansi = false;
    while (pos < len) {
        unsigned char ch = (unsigned char)ansi_line[pos];
        if (ch == 0x1b && pos + 1 < len && ansi_line[pos + 1] == '[') {
            size_t start = pos;
            pos += 2;
            while (pos < len && ((unsigned char)ansi_line[pos] < 0x40 ||
                                 (unsigned char)ansi_line[pos] > 0x7e)) {
                pos++;
            }
            if (pos < len) {
                pos++;
            }
            sb_append_n(&b, ansi_line + start, pos - start);
            saw_ansi = true;
            continue;
        }
        if (ch == '\t') {
            if (used + 1 > limit) {
                break;
            }
            sb_append_n(&b, " ", 1);
            used++;
            pos++;
            continue;
        }
        if (ch < 0x20 || ch == 0x7f) {
            pos++;
            continue;
        }
        int    cw = 1;
        size_t next = utf8_next_char(ansi_line, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        if (cw < 0) {
            cw = 0;
        }
        if (used + cw > limit) {
            break;
        }
        sb_append_n(&b, ansi_line + pos, next - pos);
        used += cw;
        pos = next;
    }
    if (saw_ansi) {
        sb_append(&b, ANSI_RESET);
    }
    char* line = b.data ? b.data : strdup("");
    if (!line) {
        sb_free(&b);
        return false;
    }
    char** ni = (char**)realloc(out->lines, (out->count + 1) * sizeof(char*));
    if (!ni) {
        free(line);
        return false;
    }
    out->lines = ni;
    out->lines[out->count++] = line;
    return true;
}

bool
tm_push_plain(tui_mermaid_result_t* out, const char* plain, const char* color, int max_cols)
{
    sbuf_t b = {0};
    if (color && color[0]) {
        sb_printf(&b, "%s%s%s", color, plain ? plain : "", ANSI_RESET);
    } else {
        sb_append(&b, plain ? plain : "");
    }
    bool ok = tm_push_line(out, b.data ? b.data : "", max_cols);
    sb_free(&b);
    return ok;
}

void
tm_clean_inline(const char* src, size_t len, char* dst, size_t cap)
{
    if (!dst || cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src || len == 0) {
        return;
    }
    sbuf_t clean = {0};
    tui_sanitize_plain(src, len, &clean, false);
    const char* p = clean.data ? clean.data : "";
    size_t      o = 0;
    bool        pending_space = false;
    while (*p && o + 1 < cap) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '<') {
            const char* gt = strchr(p + 1, '>');
            if (gt && gt - p <= 12) {
                p = gt + 1;
                pending_space = o > 0;
                continue;
            }
        }
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            if (o > 0) {
                pending_space = true;
            }
            p++;
            continue;
        }
        if (ch < 0x20) {
            p++;
            continue;
        }
        if (pending_space && o + 1 < cap) {
            dst[o++] = ' ';
            pending_space = false;
        }
        dst[o++] = (char)ch;
        p++;
    }
    while (o > 0 && dst[o - 1] == ' ') {
        o--;
    }
    dst[o] = '\0';
    tui_utf8_trim_incomplete_tail(dst);
    sb_free(&clean);
}
#include "cli/tui/coding_tui_markdown_priv.h"

#include <ctype.h>
#include <string.h>

static size_t
ansi_csi_end(const char* s, size_t len, size_t pos)
{
    size_t j = pos + 2;
    while (j < len && !((unsigned char)s[j] >= 0x40 && (unsigned char)s[j] <= 0x7e)) {
        j++;
    }
    return j < len ? j + 1 : 0;
}

static size_t
ansi_osc_end(const char* s, size_t len, size_t pos)
{
    size_t j = pos + 2;
    while (j < len) {
        if (s[j] == '\x07') {
            return j + 1;
        }
        if (s[j] == '\x1b' && j + 1 < len && s[j + 1] == '\\') {
            return j + 2;
        }
        j++;
    }
    return 0;
}

int
coding_tui_markdown_priv_visible_width(const char* s)
{
    if (!s) {
        return 0;
    }
    size_t len = strlen(s);
    size_t i = 0;
    int    total = 0;
    while (i < len) {
        if (s[i] == '\x1b' && i + 1 < len && s[i + 1] == '[') {
            size_t end = ansi_csi_end(s, len, i);
            i = end ? end : len;
            continue;
        }
        if (s[i] == '\x1b' && i + 1 < len && s[i + 1] == ']') {
            size_t end = ansi_osc_end(s, len, i);
            i = end ? end : len;
            continue;
        }
        if (s[i] == '\x1b' && i + 1 < len) {
            i += 2;
            continue;
        }
        int    w = 0;
        size_t next = utf8_next_char(s, len, i, &w);
        if (next <= i) {
            break;
        }
        total += w;
        i = next;
    }
    return total;
}

bool
coding_tui_markdown_priv_is_safe_url(const char* url)
{
    if (!url || !url[0]) {
        return false;
    }
    bool http = tolower((unsigned char)url[0]) == 'h' && tolower((unsigned char)url[1]) == 't' &&
                tolower((unsigned char)url[2]) == 't' && tolower((unsigned char)url[3]) == 'p';
    if (!http) {
        return false;
    }
    const char* rest = url + 4;
    if (*rest == 's') {
        rest++;
    }
    if (strncmp(rest, "://", 3) != 0 || rest[3] == '\0') {
        return false;
    }
    for (const unsigned char* p = (const unsigned char*)url; *p; p++) {
        if (*p <= 0x20 || *p == 0x7f || *p == 0x1b || *p == 0x07) {
            return false;
        }
    }
    return true;
}

void
coding_tui_markdown_priv_append_osc8_open(sbuf_t* out, const char* url)
{
    sb_append(out, "\x1b]8;;");
    sb_append(out, url ? url : "");
    sb_append(out, "\x1b\\");
}

void
coding_tui_markdown_priv_append_osc8_close(sbuf_t* out)
{
    sb_append(out, "\x1b]8;;\x1b\\");
}

#include "services/ai/coding/review/coding_review_impact_plan.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
    bool   oom;
} strbuf_t;

static void
sb_reserve(strbuf_t* b, size_t extra)
{
    if (b->oom) {
        return;
    }
    size_t need = b->len + extra + 1;
    if (need <= b->cap) {
        return;
    }
    size_t ncap = b->cap ? b->cap * 2 : 1024;
    while (ncap < need) {
        ncap *= 2;
    }
    char* p = (char*)realloc(b->data, ncap);
    if (!p) {
        b->oom = true;
        return;
    }
    b->data = p;
    b->cap = ncap;
}

static void
sb_n(strbuf_t* b, const char* s, size_t n)
{
    sb_reserve(b, n);
    if (b->oom) {
        return;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void
sb_s(strbuf_t* b, const char* s)
{
    if (s) {
        sb_n(b, s, strlen(s));
    }
}

static bool
starts_with(const char* s, const char* prefix)
{
    return s && prefix && strncmp(s, prefix, strlen(prefix)) == 0;
}

static bool
is_metadata_line(const char* line)
{
    static const char* const prefixes[] = {
        "diff --git",
        "index ",
        "--- ",
        "+++ ",
        "new file mode",
        "deleted file mode",
        "old mode",
        "new mode",
        "similarity index",
        "rename from",
        "rename to",
        "Binary files",
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        if (starts_with(line, prefixes[i])) {
            return true;
        }
    }
    return false;
}

static bool
parse_int_token(const char* p, int* out)
{
    while (*p && (*p == '-' || *p == '+' || isspace((unsigned char)*p))) {
        if (*p == '-' || *p == '+') {
            break;
        }
        p++;
    }
    if (*p != '-' && *p != '+') {
        return false;
    }
    p++;
    if (!isdigit((unsigned char)*p)) {
        return false;
    }
    long v = 0;
    while (isdigit((unsigned char)*p)) {
        v = v * 10 + (*p - '0');
        if (v > 100000000L) {
            return false;
        }
        p++;
    }
    *out = (int)v;
    return true;
}

static bool
parse_hunk_header(const char* line, int* old_start, int* new_start)
{
    if (!starts_with(line, "@@")) {
        return false;
    }
    const char* second = strstr(line + 2, "@@");
    if (!second) {
        return false;
    }
    const char* p = line + 2;
    while (p < second && isspace((unsigned char)*p)) {
        p++;
    }
    if (p >= second || !parse_int_token(p, old_start)) {
        return false;
    }
    while (p < second && !isspace((unsigned char)*p)) {
        p++;
    }
    while (p < second && isspace((unsigned char)*p)) {
        p++;
    }
    return p < second && parse_int_token(p, new_start);
}

char*
coding_review_annotate_diff(const char* diff)
{
    if (!diff) {
        return strdup("");
    }
    strbuf_t b = {0};
    sb_reserve(&b, strlen(diff) + 64);
    bool in_hunk = false;
    int  old_line = 0;
    int  new_line = 0;

    const char* p = diff;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      llen = nl ? (size_t)(nl - p) : strlen(p);
        bool        had_nl = (nl != NULL);
        char*       line = (char*)malloc(llen + 1);
        if (!line) {
            free(b.data);
            return NULL;
        }
        memcpy(line, p, llen);
        line[llen] = '\0';
        char outbuf[64];

        if (is_metadata_line(line)) {
            in_hunk = false;
            sb_s(&b, line);
        } else if (starts_with(line, "@@") && parse_hunk_header(line, &old_line, &new_line)) {
            in_hunk = true;
            sb_s(&b, line);
        } else if (in_hunk && line[0] == '+') {
            snprintf(outbuf, sizeof(outbuf), "%d: ", new_line++);
            sb_s(&b, outbuf);
            sb_s(&b, line + 1);
        } else if (in_hunk && line[0] == '-') {
            snprintf(outbuf, sizeof(outbuf), "%d: ", old_line++);
            sb_s(&b, outbuf);
            sb_s(&b, line + 1);
        } else if (in_hunk && line[0] == '\\') {
            sb_s(&b, line);
        } else if (in_hunk && line[0] == ' ' && line[1] != '\0') {
            snprintf(outbuf, sizeof(outbuf), "%d: ", new_line++);
            sb_s(&b, outbuf);
            sb_s(&b, line);
            old_line++;
        } else {
            sb_s(&b, line);
        }
        if (had_nl) {
            sb_s(&b, "\n");
            p = nl + 1;
        } else {
            p += llen;
        }
        free(line);
    }
    if (b.oom) {
        free(b.data);
        return NULL;
    }
    return b.data ? b.data : strdup("");
}

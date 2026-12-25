#include "cli/tui/coding_tui_markdown_priv.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    size_t off;
    size_t len;
    int    width;
    bool   is_ansi;
    bool   is_space;
} md_tok_t;

#define MD_SGR_CAP 256
#define MD_OSC_CAP 512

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
ansi_osc_end(const char* s, size_t len, size_t pos, size_t* out_st_len)
{
    size_t j = pos + 2;
    while (j < len) {
        if (s[j] == '\x07') {
            if (out_st_len) *out_st_len = 1;
            return j + 1;
        }
        if (s[j] == '\x1b' && j + 1 < len && s[j + 1] == '\\') {
            if (out_st_len) *out_st_len = 2;
            return j + 2;
        }
        j++;
    }
    return 0;
}

static void
wrap_result_add(md_wrap_result_t* r, char* line)
{
    if (r->count == r->cap) {
        int    ncap = r->cap ? r->cap * 2 : 8;
        char** n = realloc(r->lines, (size_t)ncap * sizeof(*n));
        if (!n) {
            free(line);
            return;
        }
        r->lines = n;
        r->cap = ncap;
    }
    r->lines[r->count++] = line;
}

static void
wrap_result_push_sbuf(md_wrap_result_t* r, sbuf_t* b)
{
    char* line = b->data ? b->data : strdup("");
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    wrap_result_add(r, line);
}

void
coding_tui_markdown_priv_wrap_result_free(md_wrap_result_t* r)
{
    if (!r) {
        return;
    }
    for (int i = 0; i < r->count; i++) {
        free(r->lines[i]);
    }
    free(r->lines);
    r->lines = NULL;
    r->count = 0;
    r->cap = 0;
}

static void
track_sgr(char* active, size_t* active_len, const char* tok, size_t tlen)
{
    if ((tlen == 4 && memcmp(tok, "\x1b[0m", 4) == 0) ||
        (tlen == 3 && memcmp(tok, "\x1b[m", 3) == 0)) {
        *active_len = 0;
        return;
    }
    if (*active_len + tlen < MD_SGR_CAP) {
        memcpy(active + *active_len, tok, tlen);
        *active_len += tlen;
        active[*active_len] = '\0';
    }
}

static void
track_osc8(char* active, size_t* active_len, const char* tok, size_t tlen, size_t st_len)
{
    if (tlen < 5 || memcmp(tok, "\x1b]8;", 4) != 0) {
        return;
    }
    const char* semi = memchr(tok + 4, ';', tlen - 4 - st_len);
    if (!semi) {
        return;
    }
    size_t uri_off = (size_t)(semi - tok) + 1;
    size_t uri_len = tlen - st_len - uri_off;
    if (uri_len == 0) {
        *active_len = 0;
        return;
    }
    if (tlen < MD_OSC_CAP) {
        memcpy(active, tok, tlen);
        *active_len = tlen;
        active[tlen] = '\0';
    }
}

static void
append_osc_close(sbuf_t* line)
{
    sb_append(line, "\x1b]8;;\x1b\\");
}

void
coding_tui_markdown_priv_wrap_styled(const char* src, int width, md_wrap_result_t* out)
{
    if (!out) {
        return;
    }
    out->lines = NULL;
    out->count = 0;
    out->cap = 0;
    if (width < 1) {
        width = 1;
    }
    if (!src || !src[0]) {
        wrap_result_add(out, strdup(""));
        return;
    }
    size_t len = strlen(src);
    if (len > (SIZE_MAX / sizeof(md_tok_t)) - 1) {
        wrap_result_add(out, strdup(""));
        return;
    }
    md_tok_t* toks = malloc((len + 1) * sizeof(*toks));
    if (!toks) {
        wrap_result_add(out, strdup(""));
        return;
    }
    int    n = 0;
    size_t pos = 0;
    while (pos < len) {
        md_tok_t t = {.off = pos};
        if (src[pos] == '\x1b' && pos + 1 < len && src[pos + 1] == '[') {
            size_t end = ansi_csi_end(src, len, pos);
            if (!end) {
                end = len;
            }
            t.len = end - pos;
            t.is_ansi = true;
        } else if (src[pos] == '\x1b' && pos + 1 < len && src[pos + 1] == ']') {
            size_t end = ansi_osc_end(src, len, pos, NULL);
            if (!end) {
                end = len;
            }
            t.len = end - pos;
            t.is_ansi = true;
        } else if (src[pos] == '\x1b') {
            t.len = (pos + 1 < len) ? 2 : 1;
            t.is_ansi = true;
        } else {
            size_t next = utf8_next_char(src, len, pos, &t.width);
            if (next <= pos) {
                next = pos + 1;
            }
            t.len = next - pos;
            t.is_space = (t.len == 1 && src[pos] == ' ');
        }
        toks[n++] = t;
        pos += t.len;
    }

    char   sgr[MD_SGR_CAP] = {0};
    size_t sgr_len = 0;
    char   osc[MD_OSC_CAP] = {0};
    size_t osc_len = 0;
    int    s = 0;
    while (s < n) {
        while (s < n && !toks[s].is_ansi && toks[s].is_space) {
            s++;
        }
        if (s >= n) {
            break;
        }
        int cur = 0;
        int last_break = -1;
        int k = s;
        int end = n;
        int next = n;
        while (k < n) {
            const md_tok_t* t = &toks[k];
            if (t->is_ansi || t->width == 0) {
                k++;
                continue;
            }
            if (cur + t->width <= width) {
                if (t->is_space && cur > 0) {
                    last_break = k;
                }
                cur += t->width;
                k++;
                continue;
            }
            if (last_break > s) {
                end = last_break;
                next = last_break + 1;
            } else if (cur == 0 && !t->is_space) {
                /* Wide character wider than the column: keep it and move on. */
                k++;
                end = k;
                next = k;
            } else {
                if (t->is_space) {
                    k++;
                }
                end = k;
                next = k;
            }
            break;
        }
        if (end == n) {
            next = n;
        }
        if (next <= s) {
            next = s + 1;
        }
        if (end <= s) {
            end = s + 1;
            if (end > n) end = n;
        }

        sbuf_t line = {0};
        if (osc_len > 0) {
            sb_append_n(&line, osc, osc_len);
        }
        if (sgr_len > 0) {
            sb_append_n(&line, sgr, sgr_len);
        }
        for (int i = s; i < end; i++) {
            const md_tok_t* t = &toks[i];
            sb_append_n(&line, src + t->off, t->len);
            if (!t->is_ansi) {
                continue;
            }
            if (t->len >= 3 && src[t->off + 1] == '[' && src[t->off + t->len - 1] == 'm') {
                track_sgr(sgr, &sgr_len, src + t->off, t->len);
            } else if (t->len >= 4 && src[t->off + 1] == ']' && src[t->off + 2] == '8' &&
                       src[t->off + 3] == ';') {
                size_t term = 0;
                ansi_osc_end(src, len, t->off, &term);
                track_osc8(osc, &osc_len, src + t->off, t->len, term);
            }
        }
        if (osc_len > 0) {
            append_osc_close(&line);
        }
        if (sgr_len > 0 || osc_len > 0) {
            sb_append(&line, ANSI_RESET);
        }
        wrap_result_push_sbuf(out, &line);
        s = next;
    }
    if (out->count == 0) {
        wrap_result_add(out, strdup(""));
    }
    free(toks);
}

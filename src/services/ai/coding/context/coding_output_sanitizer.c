#include "services/ai/coding/context/coding_output_sanitizer.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define OS_FLAT_LIMIT 2048
#define OS_FOLD_THRESHOLD 4096
#define OS_CONTEXT_RADIUS 2
#define OS_FOLD_MIN_RUN 12

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} os_buf_t;

typedef struct {
    char*  line;
    size_t len;
    bool   important;
    bool   keep;
} os_line_t;

static bool
os_buf_reserve(os_buf_t* b, size_t add)
{
    if (b->len + add + 1 <= b->cap) {
        return true;
    }
    size_t cap = b->cap ? b->cap : 1024;
    while (cap < b->len + add + 1) {
        cap *= 2;
    }
    char* nb = (char*)realloc(b->data, cap);
    if (!nb) {
        return false;
    }
    b->data = nb;
    b->cap = cap;
    return true;
}

static bool
os_buf_append_n(os_buf_t* b, const char* s, size_t n)
{
    if (!os_buf_reserve(b, n)) {
        return false;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return true;
}

static bool
os_important(const char* line)
{
    if (!line || !line[0]) {
        return false;
    }
    static const char* const k_markers[] = {
        "error",
        "fatal",
        "panic",
        "traceback",
        "exception",
        "assert",
        "fail",
        "undefined reference",
        "cannot find",
        "not found",
        "permission denied",
        "test result:",
        "tests run:",
        "segmentation fault",
        "core dumped",
        "stack backtrace",
        "warning:",
        "syntaxerror",
        "typeerror",
        "npm err!",
        "compilation terminated",
    };
    for (size_t i = 0; i < sizeof(k_markers) / sizeof(k_markers[0]); i++) {
        if (strcasestr(line, k_markers[i]) != NULL) {
            return true;
        }
    }
    return false;
}

/* Strip ANSI escapes and normalize CR/CRLF into plain newlines. */
static char*
os_normalize(const char* text, size_t len, size_t* out_len)
{
    char*  out = (char*)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    size_t w = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == 0x1b && i + 1 < len) {
            unsigned char n = (unsigned char)text[i + 1];
            if (n == '[') {
                i += 2;
                while (i < len) {
                    unsigned char e = (unsigned char)text[i];
                    if (e >= 0x40 && e <= 0x7e) {
                        break;
                    }
                    i++;
                }
                continue;
            }
            if (n == ']') {
                i += 2;
                while (i < len) {
                    if (text[i] == '\a') {
                        break;
                    }
                    if (text[i] == 0x1b && i + 1 < len && text[i + 1] == '\\') {
                        i++;
                        break;
                    }
                    i++;
                }
                continue;
            }
        }
        if (c == '\r') {
            if (i + 1 < len && text[i + 1] == '\n') {
                continue;
            }
            c = '\n';
        }
        out[w++] = (char)c;
    }
    out[w] = '\0';
    *out_len = w;
    return out;
}

static void
os_mark_lines(os_line_t* lines, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (os_important(lines[i].line)) {
            lines[i].important = true;
            size_t lo = i > OS_CONTEXT_RADIUS ? i - OS_CONTEXT_RADIUS : 0;
            size_t hi = i + OS_CONTEXT_RADIUS < n ? i + OS_CONTEXT_RADIUS : n - 1;
            for (size_t k = lo; k <= hi; k++) {
                lines[k].keep = true;
            }
        }
    }
}

static bool
os_emit_line(os_buf_t* b, const char* line, size_t len, bool* first)
{
    if (!*first) {
        if (!os_buf_append_n(b, "\n", 1)) {
            return false;
        }
    }
    *first = false;
    return os_buf_append_n(b, line, len);
}

static bool
os_emit_marker(os_buf_t* b, const char* fmt, size_t n, bool* first)
{
    char   tmp[128];
    int    m = snprintf(tmp, sizeof(tmp), fmt, n);
    if (m < 0) {
        return true;
    }
    return os_emit_line(b, tmp, (size_t)m, first);
}

static char*
os_fold_lines(os_line_t* lines, size_t n)
{
    os_buf_t out = {0};
    bool     first = true;
    size_t   i = 0;
    while (i < n) {
        /* Collapse consecutive identical lines. */
        size_t j = i + 1;
        while (j < n && lines[j].len == lines[i].len &&
               memcmp(lines[j].line, lines[i].line, lines[i].len) == 0) {
            j++;
        }
        if (j - i >= 3) {
            if (!os_emit_line(&out, lines[i].line, lines[i].len, &first)) {
                free(out.data);
                return NULL;
            }
            if (!os_emit_marker(&out, "... [line repeated %zu times total]", j - i, &first)) {
                free(out.data);
                return NULL;
            }
            i = j;
            continue;
        }
        if (lines[i].keep) {
            if (!os_emit_line(&out, lines[i].line, lines[i].len, &first)) {
                free(out.data);
                return NULL;
            }
            i++;
            continue;
        }
        size_t run_start = i;
        while (i < n && !lines[i].keep) {
            i++;
        }
        size_t run_len = i - run_start;
        if (run_len > OS_FOLD_MIN_RUN) {
            for (size_t k = run_start; k < run_start + 2; k++) {
                if (!os_emit_line(&out, lines[k].line, lines[k].len, &first)) {
                    free(out.data);
                    return NULL;
                }
            }
            if (!os_emit_marker(&out, "... [%zu lines folded]", run_len - 4, &first)) {
                free(out.data);
                return NULL;
            }
            for (size_t k = i - 2; k < i; k++) {
                if (!os_emit_line(&out, lines[k].line, lines[k].len, &first)) {
                    free(out.data);
                    return NULL;
                }
            }
        } else {
            for (size_t k = run_start; k < i; k++) {
                if (!os_emit_line(&out, lines[k].line, lines[k].len, &first)) {
                    free(out.data);
                    return NULL;
                }
            }
        }
    }
    if (!out.data) {
        out.data = strdup("");
    }
    return out.data;
}

static char*
os_hard_bound(const char* folded, size_t flen, size_t budget, os_line_t* lines, size_t n)
{
    (void)folded;
    if (budget < 128) {
        budget = 128;
    }
    os_buf_t out = {0};
    bool     first = true;
    size_t   important_total = 0;
    for (size_t i = 0; i < n; i++) {
        if (lines[i].important) {
            important_total += lines[i].len + 1;
        }
    }
    if (important_total > 0 && important_total < budget * 4 / 5) {
        for (size_t i = 0; i < n; i++) {
            if (!lines[i].important) {
                continue;
            }
            if (!os_emit_line(&out, lines[i].line, lines[i].len, &first)) {
                free(out.data);
                return NULL;
            }
        }
        /* Fill the remaining budget with the newest non-important lines, in order. */
        size_t tail = budget > out.len ? budget - out.len : 0;
        if (tail > 40) {
            tail -= 40;
        } else {
            tail = 0;
        }
        size_t tail_start = n;
        size_t tail_bytes = 0;
        for (size_t k = n; k > 0; k--) {
            size_t idx = k - 1;
            if (lines[idx].important) {
                continue;
            }
            size_t need = lines[idx].len + 1;
            if (tail_bytes + need > tail) {
                break;
            }
            tail_bytes += need;
            tail_start = idx;
        }
        if (tail_start < n) {
            static const char k_tail_marker[] = "... [recent tail] ...";
            if (!os_emit_line(&out, k_tail_marker, sizeof(k_tail_marker) - 1, &first)) {
                free(out.data);
                return NULL;
            }
            for (size_t k = tail_start; k < n; k++) {
                if (lines[k].important) {
                    continue;
                }
                if (!os_emit_line(&out, lines[k].line, lines[k].len, &first)) {
                    free(out.data);
                    return NULL;
                }
            }
        }
        return out.data ? out.data : strdup("");
    }
    /* No error digest fits: bounded head/tail over the folded text. */
    size_t fl = flen;
    if (fl <= budget) {
        return strdup(folded);
    }
    size_t head = budget * 40 / 100;
    size_t tail = budget - head;
    char   marker[128];
    int    ml = snprintf(marker, sizeof(marker), "\n... [%zu of %zu bytes omitted] ...\n", fl - head - tail, fl);
    if (ml < 0) {
        ml = 0;
    }
    char* res = (char*)malloc(head + (size_t)ml + tail + 1);
    if (!res) {
        return NULL;
    }
    size_t pos = 0;
    memcpy(res + pos, folded, head);
    pos += head;
    memcpy(res + pos, marker, (size_t)ml);
    pos += (size_t)ml;
    if (tail > 0) {
        memcpy(res + pos, folded + fl - tail, tail);
        pos += tail;
    }
    res[pos] = '\0';
    return res;
}

char*
coding_output_sanitize(const char* text, size_t len, size_t budget, size_t* out_len)
{
    if (out_len) {
        *out_len = 0;
    }
    if (!text || len == 0) {
        char* empty = strdup("");
        return empty;
    }
    if (budget == 0) {
        budget = 40u * 1024u;
    }
    if (len <= OS_FLAT_LIMIT && len <= budget) {
        char* copy = (char*)malloc(len + 1);
        if (!copy) {
            return NULL;
        }
        memcpy(copy, text, len);
        copy[len] = '\0';
        if (out_len) {
            *out_len = len;
        }
        return copy;
    }

    size_t norm_len = 0;
    char*  norm = os_normalize(text, len, &norm_len);
    if (!norm) {
        return NULL;
    }
    size_t lines_cap = 256;
    size_t lines_n = 0;
    os_line_t* lines = (os_line_t*)calloc(lines_cap, sizeof(os_line_t));
    if (!lines) {
        free(norm);
        return NULL;
    }
    char* p = norm;
    while (true) {
        if (lines_n == lines_cap) {
            lines_cap *= 2;
            os_line_t* nl = (os_line_t*)realloc(lines, lines_cap * sizeof(os_line_t));
            if (!nl) {
                free(lines);
                free(norm);
                return NULL;
            }
            lines = nl;
        }
        char* nl = strchr(p, '\n');
        size_t l = nl ? (size_t)(nl - p) : strlen(p);
        if (nl) {
            *nl = '\0';
        }
        lines[lines_n].line = p;
        lines[lines_n].len = l;
        /* Trim trailing spaces for cleaner comparisons/display. */
        while (l > 0 && (lines[lines_n].line[l - 1] == ' ' || lines[lines_n].line[l - 1] == '\t')) {
            lines[lines_n].line[--l] = '\0';
        }
        lines[lines_n].len = l;
        lines_n++;
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    if (lines_n > 1 && lines[lines_n - 1].len == 0) {
        lines_n--;
    }
    os_mark_lines(lines, lines_n);

    bool has_important = false;
    for (size_t i = 0; i < lines_n; i++) {
        if (lines[i].important) {
            has_important = true;
            break;
        }
    }
    if (!has_important && norm_len <= len && len <= OS_FOLD_THRESHOLD) {
        free(lines);
        free(norm);
        char* copy = (char*)malloc(len + 1);
        if (!copy) {
            return NULL;
        }
        memcpy(copy, text, len);
        copy[len] = '\0';
        if (out_len) {
            *out_len = len;
        }
        return copy;
    }

    char* folded = os_fold_lines(lines, lines_n);
    if (!folded) {
        free(lines);
        free(norm);
        return NULL;
    }
    size_t fold_len = strlen(folded);
    char*  result = NULL;
    if (fold_len <= budget) {
        result = folded;
        folded = NULL;
    } else {
        result = os_hard_bound(folded, fold_len, budget, lines, lines_n);
    }
    free(folded);
    free(lines);
    free(norm);
    if (result && out_len) {
        *out_len = strlen(result);
    }
    return result;
}

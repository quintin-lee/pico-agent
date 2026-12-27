/**
 * @file tool_args_repair.c
 * @brief Bounded recovery of malformed JSON tool arguments emitted by models.
 */
#include "services/ai/tools/tool_args_repair.h"
#include "services/ai/tools/tool_args_repair_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static csilk_json_t*
ar_try_parse_object(const char* s, size_t len, bool* ok_span)
{
    *ok_span = false;
    if (!s || len == 0 || len > AI_ARGS_REPAIR_MAX_INPUT) {
        return NULL;
    }
    csilk_json_t* j = csilk_json_parse_len(s, len);
    if (!j) {
        return NULL;
    }
    if (!csilk_json_is_object(j)) {
        csilk_json_free(j);
        return NULL;
    }
    *ok_span = true;
    return j;
}

/* Extract the first balanced {...} span, ignoring fences and prose. Returns a
 * heap copy and sets out_len, or NULL when no balanced object is found. */
static char*
ar_extract_object_span(const char* raw, size_t raw_len, size_t* out_len)
{
    if (!raw || raw_len == 0) {
        return NULL;
    }
    const char* start = raw;
    const char* end = raw + raw_len;
    if (raw_len >= 3 && (unsigned char)start[0] == 0xEF && (unsigned char)start[1] == 0xBB &&
        (unsigned char)start[2] == 0xBF) {
        start += 3;
    }
    const char* open = memchr(start, '{', (size_t)(end - start));
    if (!open) {
        return NULL;
    }
    /* Walk to the matching closing brace, respecting quoted strings. */
    int         depth = 0;
    char        quote = 0;
    bool        esc = false;
    const char* close = NULL;
    for (const char* p = open; p < end; p++) {
        char c = *p;
        if (quote) {
            if (esc) {
                esc = false;
            } else if (c == '\\') {
                esc = true;
            } else if (c == quote) {
                quote = 0;
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '{') {
            depth++;
        } else if (c == '}') {
            depth--;
            if (depth == 0) {
                close = p;
                break;
            }
        }
    }
    if (!close) {
        close = end - 1;
    }
    size_t len = (size_t)(close - open + 1);
    if (len > AI_ARGS_REPAIR_MAX_INPUT) {
        len = AI_ARGS_REPAIR_MAX_INPUT;
    }
    char* out = (char*)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    memcpy(out, open, len);
    out[len] = '\0';
    *out_len = len;
    return out;
}

typedef struct {
    char*  data;
    size_t cap;
    size_t len;
    bool   overflow;
} ar_buf_t;

static void
ar_put(ar_buf_t* b, char c)
{
    if (b->overflow || b->len + 1 >= b->cap) {
        b->overflow = true;
        return;
    }
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

static void
ar_put_n(ar_buf_t* b, const char* s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        ar_put(b, s[i]);
    }
}

static void
ar_put_escaped_char(ar_buf_t* b, char c, char src_quote)
{
    if (c == '\n') {
        ar_put_n(b, "\\n", 2);
    } else if (c == '\r') {
        ar_put_n(b, "\\r", 2);
    } else if (c == '\t') {
        ar_put_n(b, "\\t", 2);
    } else if (c == '"' && src_quote == '\'') {
        ar_put_n(b, "\\\"", 2);
    } else if (c == '\\' && src_quote == '\'') {
        ar_put_n(b, "\\\\", 2);
    } else {
        ar_put(b, c);
    }
}

/* Copy a quoted string token, converting single-quoted strings to double-quoted
 * JSON strings and escaping raw control characters. */
static const char*
ar_rewrite_string(ar_buf_t* b, const char* p, const char* end)
{
    char quote = *p++;
    ar_put(b, '"');
    while (p < end) {
        char c = *p++;
        if (c == '\\' && p < end) {
            char next = *p++;
            if (next == '\'' && quote == '\'') {
                ar_put(b, '\'');
            } else if (next == '"' && quote == '\'') {
                ar_put_n(b, "\\\"", 2);
            } else {
                ar_put(b, '\\');
                ar_put(b, next);
            }
            continue;
        }
        if (c == quote) {
            break;
        }
        ar_put_escaped_char(b, c, quote);
    }
    ar_put(b, '"');
    return p;
}

static const char*
ar_skip_comments_ws(const char* p, const char* end)
{
    while (p < end) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
        } else if (p + 1 < end && p[0] == '/' && p[1] == '/') {
            p += 2;
            while (p < end && *p != '\n') {
                p++;
            }
        } else if (p + 1 < end && p[0] == '/' && p[1] == '*') {
            p += 2;
            while (p + 1 < end && !(p[0] == '*' && p[1] == '/')) {
                p++;
            }
            p = (p + 1 < end) ? p + 2 : end;
        } else {
            break;
        }
    }
    return p;
}

static bool
ar_ident_equals_ci(const char* s, size_t n, const char* lit)
{
    size_t ln = strlen(lit);
    if (n != ln) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i])) {
            return false;
        }
    }
    return true;
}

static bool
ar_is_ident_char(char c)
{
    return isalnum((unsigned char)c) || c == '_' || c == '$' || c == '-';
}

/* Rewrite a JSON-ish object text into strict JSON. */
static char*
ar_repair_text(const char* src, size_t len, size_t* out_len)
{
    if (!src || len == 0) {
        return NULL;
    }
    ar_buf_t b = {0};
    b.cap = len * 2 + 128;
    if (b.cap > AI_ARGS_REPAIR_MAX_INPUT * 2) {
        b.cap = AI_ARGS_REPAIR_MAX_INPUT * 2;
    }
    b.data = (char*)malloc(b.cap);
    if (!b.data) {
        return NULL;
    }
    b.data[0] = '\0';

    const char* p = src;
    const char* end = src + len;
    char        prev_sig = 0;
    while (p < end) {
        char c = *p;
        if (c == '"' || c == '\'') {
            p = ar_rewrite_string(&b, p, end);
            prev_sig = '"';
            continue;
        }
        if (c == '/' && p + 1 < end && (p[1] == '/' || p[1] == '*')) {
            p = ar_skip_comments_ws(p, end);
            continue;
        }
        if (c == ',') {
            const char* q = ar_skip_comments_ws(p + 1, end);
            if (q < end && (*q == '}' || *q == ']')) {
                p++;
                continue;
            }
            ar_put(&b, c);
            prev_sig = c;
            p++;
            continue;
        }
        if (isalpha((unsigned char)c) || c == '_' || c == '$') {
            const char* s = p;
            while (p < end && ar_is_ident_char(*p)) {
                p++;
            }
            size_t      n = (size_t)(p - s);
            const char* q = ar_skip_comments_ws(p, end);
            bool        is_key = (n > 0 && n <= AI_ARGS_REPAIR_IDENT_MAX && q < end && *q == ':' &&
                           (prev_sig == '{' || prev_sig == ','));
            if (is_key) {
                ar_put(&b, '"');
                ar_put_n(&b, s, n);
                ar_put(&b, '"');
                prev_sig = '"';
            } else if (ar_ident_equals_ci(s, n, "true")) {
                ar_put_n(&b, "true", 4);
                prev_sig = 'e';
            } else if (ar_ident_equals_ci(s, n, "false")) {
                ar_put_n(&b, "false", 5);
                prev_sig = 'e';
            } else if (ar_ident_equals_ci(s, n, "none") || ar_ident_equals_ci(s, n, "null")) {
                ar_put_n(&b, "null", 4);
                prev_sig = 'l';
            } else {
                ar_put_n(&b, s, n);
                prev_sig = s[n - 1];
            }
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            p++;
            continue;
        }
        ar_put(&b, c);
        if (c != ' ' && c != '\t') {
            prev_sig = c;
        }
        p++;
    }
    if (b.overflow) {
        free(b.data);
        return NULL;
    }
    *out_len = b.len;
    return b.data;
}

csilk_json_t*
ai_tool_args_parse_or_repair(const char* raw, bool* repaired)
{
    if (repaired) {
        *repaired = false;
    }
    if (!raw || raw[0] == '\0') {
        return csilk_json_object();
    }
    size_t raw_len = strlen(raw);
    if (raw_len > AI_ARGS_REPAIR_MAX_INPUT) {
        return NULL;
    }

    bool ok = false;
    csilk_json_t* direct = ar_try_parse_object(raw, raw_len, &ok);
    if (direct) {
        return direct;
    }

    size_t span_len = 0;
    char*  span = ar_extract_object_span(raw, raw_len, &span_len);
    if (!span) {
        csilk_json_t* kv = ai_tool_args_kv_fallback(raw, raw_len);
        if (kv && repaired) {
            *repaired = true;
        }
        return kv;
    }
    csilk_json_t* parsed = ar_try_parse_object(span, span_len, &ok);
    if (parsed) {
        free(span);
        if (repaired) {
            *repaired = true;
        }
        return parsed;
    }

    size_t fixed_len = 0;
    char*  fixed = ar_repair_text(span, span_len, &fixed_len);
    free(span);
    if (fixed) {
        parsed = ar_try_parse_object(fixed, fixed_len, &ok);
        free(fixed);
        if (parsed) {
            if (repaired) {
                *repaired = true;
            }
            return parsed;
        }
    }

    csilk_json_t* kv = ai_tool_args_kv_fallback(raw, raw_len);
    if (kv && repaired) {
        *repaired = true;
    }
    return kv;
}

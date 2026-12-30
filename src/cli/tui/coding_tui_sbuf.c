#include "cli/tui/coding_tui_priv.h"

#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

void
sb_reserve(sbuf_t* b, size_t extra)
{
    if (b->len + extra + 1 <= b->cap) {
        return;
    }
    size_t ncap = (b->cap == 0) ? 1024 : b->cap * 2;
    while (ncap < b->len + extra + 1) {
        ncap *= 2;
    }
    char* nb = (char*)realloc(b->data, ncap);
    if (!nb) {
        return;
    }
    b->data = nb;
    b->cap = ncap;
}

void
sb_append_n(sbuf_t* b, const char* s, size_t n)
{
    if (!s || n == 0) {
        return;
    }
    sb_reserve(b, n);
    if (b->len + n + 1 > b->cap) {
        return;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void
sb_append(sbuf_t* b, const char* s)
{
    if (s) {
        sb_append_n(b, s, strlen(s));
    }
}

void
sb_append_n_clamped(sbuf_t* b, const char* s, size_t n, size_t limit)
{
    if (!s || n == 0 || limit == 0) {
        return;
    }
    if (b->len >= limit) {
        return; /* buffer full: drop the remainder instead of growing unbounded */
    }
    if (n > limit - b->len) {
        n = limit - b->len;
    }
    sb_append_n(b, s, n);
}

void
sb_printf(sbuf_t* b, const char* fmt, ...)
{
    char    tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    if ((size_t)n < sizeof(tmp)) {
        sb_append_n(b, tmp, (size_t)n);
        return;
    }
    char* heap = (char*)malloc((size_t)n + 1);
    if (!heap) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(heap, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb_append_n(b, heap, (size_t)n);
    free(heap);
}

void
sb_clear(sbuf_t* b)
{
    b->len = 0;
    if (b->data) {
        b->data[0] = '\0';
    }
}

void
sb_free(sbuf_t* b)
{
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

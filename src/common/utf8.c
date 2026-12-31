#include "common/utf8.h"

#include <stdbool.h>
#include <string.h>

static bool
utf8_is_continuation(unsigned char c)
{
    return (c & 0xC0) == 0x80;
}

static size_t
utf8_sequence_len(unsigned char lead)
{
    if ((lead & 0x80) == 0) {
        return 1;
    }
    if ((lead & 0xE0) == 0xC0) {
        return 2;
    }
    if ((lead & 0xF0) == 0xE0) {
        return 3;
    }
    if ((lead & 0xF8) == 0xF0) {
        return 4;
    }
    return 0;
}

size_t
pico_utf8_trim_incomplete(const char* s, size_t len)
{
    if (!s || len == 0) {
        return 0;
    }
    size_t i = len;
    size_t cont = 0;
    while (i > 0 && cont < 3 && utf8_is_continuation((unsigned char)s[i - 1])) {
        i--;
        cont++;
    }
    if (i == 0) {
        return 0;
    }
    size_t        lead = i - 1;
    size_t        need = utf8_sequence_len((unsigned char)s[lead]);
    size_t        have = len - lead;
    if (need > 1 && have < need) {
        return lead;
    }
    return len;
}

size_t
pico_utf8_prefix_len(const char* s, size_t max_bytes)
{
    if (!s) {
        return 0;
    }
    size_t slen = strlen(s);
    if (max_bytes >= slen) {
        return pico_utf8_trim_incomplete(s, slen);
    }
    size_t cut = max_bytes;
    while (cut > 0 && utf8_is_continuation((unsigned char)s[cut])) {
        cut--;
    }
    return cut;
}

void
pico_utf8_copy(char* dst, size_t cap, const char* src)
{
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = pico_utf8_prefix_len(src, cap - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

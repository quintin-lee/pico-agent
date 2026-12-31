#include "services/ai/coding/context/coding_skills_priv.h"

#include <string.h>

size_t
coding_skills_priv_utf8_prefix_len(const char* s, size_t max_bytes)
{
    if (!s) {
        return 0;
    }
    size_t i = 0;
    while (i < max_bytes && s[i] != '\0') {
        unsigned char c = (unsigned char)s[i];
        size_t        seq = 1;
        if ((c & 0xE0) == 0xC0) {
            seq = 2;
        } else if ((c & 0xF0) == 0xE0) {
            seq = 3;
        } else if ((c & 0xF8) == 0xF0) {
            seq = 4;
        }
        if (seq > 1) {
            if (i + seq > max_bytes) {
                break;
            }
            bool complete = true;
            for (size_t k = 1; k < seq; k++) {
                if (s[i + k] == '\0' || ((unsigned char)s[i + k] & 0xC0) != 0x80) {
                    complete = false;
                    break;
                }
            }
            if (!complete) {
                break;
            }
        }
        i += seq;
    }
    return i;
}

void
coding_skills_priv_utf8_copy(char* dst, size_t dst_cap, const char* src)
{
    if (!dst || dst_cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = coding_skills_priv_utf8_prefix_len(src, dst_cap - 1);
    if (n > 0) {
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

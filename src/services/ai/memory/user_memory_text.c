#include "services/ai/memory/user_memory.h"
#include "services/ai/memory/user_memory_internal.h"
#include <stdio.h>
#include <string.h>

static uint64_t
fnv1a_64(const char* s)
{
    uint64_t h = 14695981039346656037ULL;
    if (!s) {
        return h;
    }
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

bool
ai_user_memory_validate_kind(const char* kind)
{
    return kind && (strcmp(kind, "profile") == 0 || strcmp(kind, "preference") == 0 ||
                    strcmp(kind, "rule") == 0 || strcmp(kind, "fact") == 0);
}

void
ai_user_memory_normalize_key(const char* raw_key,
                             const char* fallback_title,
                             char*       out,
                             size_t      out_sz)
{
    if (!out || out_sz == 0) {
        return;
    }
    out[0] = '\0';

    const char* src = (raw_key && raw_key[0]) ? raw_key : fallback_title;
    if (!src || !src[0]) {
        snprintf(out, out_sz, "mem_default");
        return;
    }

    char   slug[65];
    size_t j = 0;
    bool   prev_underscore = false;
    for (const unsigned char* p = (const unsigned char*)src; *p && j < 64; p++) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            slug[j++] = (char)c;
            prev_underscore = false;
        } else if (c >= 'A' && c <= 'Z') {
            slug[j++] = (char)(c - 'A' + 'a');
            prev_underscore = false;
        } else if (c == '-' || c == '_') {
            if (!prev_underscore && j > 0) {
                slug[j++] = '_';
                prev_underscore = true;
            }
        } else if (c == ' ' || c == '\t' || c == ':' || c == '.') {
            if (!prev_underscore && j > 0) {
                slug[j++] = '_';
                prev_underscore = true;
            }
        }
    }
    while (j > 0 && slug[j - 1] == '_') {
        j--;
    }
    slug[j] = '\0';

    if (j >= 3) {
        snprintf(out, out_sz, "%s", slug);
    } else {
        uint64_t h = fnv1a_64(src);
        snprintf(out, out_sz, "mem_%016llx", (unsigned long long)h);
    }
}

size_t
ai_user_memory_utf8_prefix_len(const char* buf, size_t len)
{
    if (!buf || len == 0) {
        return 0;
    }
    size_t i = len;
    while (i > 0 && ((unsigned char)buf[i - 1] & 0xC0) == 0x80) {
        i--;
    }
    if (i < len) {
        if (i == 0) {
            return 0;
        }
        unsigned char lead = (unsigned char)buf[i - 1];
        size_t        expected = 1;
        if ((lead & 0xE0) == 0xC0) {
            expected = 2;
        } else if ((lead & 0xF0) == 0xE0) {
            expected = 3;
        } else if ((lead & 0xF8) == 0xF0) {
            expected = 4;
        }
        if (len - (i - 1) < expected) {
            return i - 1;
        }
        return len;
    }
    unsigned char last = (unsigned char)buf[len - 1];
    if (last >= 0xC0) {
        return len - 1;
    }
    return len;
}

void
ai_user_memory_sanitize_text(const char* in, char* out, size_t out_sz)
{
    if (!out || out_sz == 0) {
        return;
    }
    out[0] = '\0';
    if (!in || !in[0]) {
        return;
    }

    char*  buf = out;
    size_t j = 0;
    bool   prev_space = true;
    for (size_t i = 0; in[i] != '\0' && j + 1 < out_sz; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c < 0x20 || c == 0x7f) {
            if (!prev_space && j + 1 < out_sz) {
                buf[j++] = ' ';
                prev_space = true;
            }
            continue;
        }
        if (c == '`') {
            buf[j++] = '\'';
            prev_space = false;
            continue;
        }
        if (c == '[' || c == ']') {
            buf[j++] = (c == '[') ? '(' : ')';
            prev_space = false;
            continue;
        }
        if (c == ' ') {
            if (!prev_space) {
                buf[j++] = ' ';
                prev_space = true;
            }
            continue;
        }
        buf[j++] = (char)c;
        prev_space = false;
    }
    j = ai_user_memory_utf8_prefix_len(buf, j);
    while (j > 0 && buf[j - 1] == ' ') {
        j--;
    }
    buf[j] = '\0';
}

void
ai_user_memory_build_multiturn_query(const csilk_json_t* history,
                                     const char*         current_query,
                                     char*               out,
                                     size_t              out_sz)
{
    if (!out || out_sz == 0) {
        return;
    }
    out[0] = '\0';
    if (!current_query || !current_query[0]) {
        return;
    }
    size_t qlen = strlen(current_query);
    bool   need_ctx =
        (qlen <= 96) || strstr(current_query, "this") != NULL ||
        strstr(current_query, "that") != NULL || strstr(current_query, "earlier") != NULL ||
        strstr(current_query, "before") != NULL || strstr(current_query, "above") != NULL ||
        strstr(current_query, "per the rule") != NULL || strstr(current_query, "continue") != NULL;

    if (need_ctx && history && csilk_json_is_array(history)) {
        size_t hsz = csilk_json_array_size(history);
        for (size_t i = hsz; i > 0; i--) {
            const csilk_json_t* item = csilk_json_array_get(history, i - 1);
            if (!item) {
                continue;
            }
            const char* role = csilk_json_get_string(item, "role");
            const char* content = csilk_json_get_string(item, "content");
            if (!role || strcmp(role, "user") != 0 || !content || !content[0]) {
                continue;
            }
            if (strcmp(content, current_query) == 0) {
                continue;
            }
            char prev_buf[121];
            ai_user_memory_sanitize_text(content, prev_buf, sizeof(prev_buf));
            if (prev_buf[0]) {
                snprintf(out, out_sz, "%s %s", current_query, prev_buf);
                size_t len = ai_user_memory_utf8_prefix_len(out, strlen(out));
                out[len] = '\0';
                return;
            }
        }
    }

    snprintf(out, out_sz, "%s", current_query);
    size_t len = ai_user_memory_utf8_prefix_len(out, strlen(out));
    out[len] = '\0';
}

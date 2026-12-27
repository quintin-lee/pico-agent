/**
 * @file tool_args_repair_kv.c
 * @brief Last-resort key=value / key: value line extraction for malformed tool arguments.
 */
#include "services/ai/tools/tool_args_repair_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char*
ar_trim_range(const char* s, size_t len, size_t* out_len)
{
    while (len > 0 && isspace((unsigned char)*s)) {
        s++;
        len--;
    }
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        len--;
    }
    char* out = (char*)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    memcpy(out, s, len);
    out[len] = '\0';
    *out_len = len;
    return out;
}

static bool
ar_sb_append(char** buf, size_t* len, size_t* cap, const char* s, size_t n)
{
    if (*len + n + 1 > *cap) {
        size_t ncap = (*cap == 0) ? 256 : *cap * 2;
        while (ncap < *len + n + 1) {
            ncap *= 2;
        }
        if (ncap > AI_ARGS_REPAIR_MAX_INPUT * 2) {
            return false;
        }
        char* nb = (char*)realloc(*buf, ncap);
        if (!nb) {
            return false;
        }
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = '\0';
    return true;
}

static bool
ar_sb_append_json_string(char** buf, size_t* len, size_t* cap, const char* s)
{
    if (!ar_sb_append(buf, len, cap, "\"", 1)) {
        return false;
    }
    for (const char* p = s ? s : ""; *p; p++) {
        char esc[8];
        size_t en = 0;
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            esc[0] = '\\';
            esc[1] = (char)c;
            en = 2;
        } else if (c == '\n') {
            esc[0] = '\\';
            esc[1] = 'n';
            en = 2;
        } else if (c == '\r') {
            esc[0] = '\\';
            esc[1] = 'r';
            en = 2;
        } else if (c == '\t') {
            esc[0] = '\\';
            esc[1] = 't';
            en = 2;
        } else if (c < 0x20) {
            snprintf(esc, sizeof(esc), "\\u%04x", c);
            en = 6;
        } else {
            esc[0] = (char)c;
            en = 1;
        }
        if (!ar_sb_append(buf, len, cap, esc, en)) {
            return false;
        }
    }
    return ar_sb_append(buf, len, cap, "\"", 1);
}

csilk_json_t*
ai_tool_args_kv_fallback(const char* raw, size_t raw_len)
{
    if (!raw || raw_len == 0) {
        return NULL;
    }
    char*  json = NULL;
    size_t json_len = 0;
    size_t json_cap = 0;
    if (!ar_sb_append(&json, &json_len, &json_cap, "{", 1)) {
        return NULL;
    }
    int    fields = 0;
    size_t pos = 0;
    while (pos < raw_len && fields < 32) {
        size_t line_start = pos;
        while (pos < raw_len && raw[pos] != '\n') {
            pos++;
        }
        size_t line_len = pos - line_start;
        if (pos < raw_len) {
            pos++;
        }
        char* line = ar_trim_range(raw + line_start, line_len, &line_len);
        if (!line) {
            continue;
        }
        if (!line[0] || line[0] == '#' || line[0] == '`' || line[0] == '{' || line[0] == '}') {
            free(line);
            continue;
        }
        char* sep = NULL;
        for (char* p = line; *p; p++) {
            if (*p == ':' || *p == '=') {
                sep = p;
                break;
            }
        }
        if (!sep) {
            free(line);
            continue;
        }
        *sep = '\0';
        char* key = line;
        char* key_end = key + strlen(key);
        while (key_end > key && isspace((unsigned char)key_end[-1])) {
            *--key_end = '\0';
        }
        while (*key && (isspace((unsigned char)*key) || *key == '"' || *key == '\'')) {
            key++;
        }
        size_t klen = strlen(key);
        while (klen > 0 && (isspace((unsigned char)key[klen - 1]) || key[klen - 1] == '"' ||
                            key[klen - 1] == '\'')) {
            key[--klen] = '\0';
        }
        bool valid_key = klen > 0 && klen <= AI_ARGS_REPAIR_IDENT_MAX;
        for (size_t i = 0; valid_key && i < klen; i++) {
            if (!(isalnum((unsigned char)key[i]) || key[i] == '_' || key[i] == '-' || key[i] == '$')) {
                valid_key = false;
            }
        }
        if (!valid_key) {
            free(line);
            continue;
        }
        char* val = sep + 1;
        while (*val && isspace((unsigned char)*val)) {
            val++;
        }
        size_t vlen = strlen(val);
        if (vlen >= 2 &&
            ((val[0] == '"' && val[vlen - 1] == '"') || (val[0] == '\'' && val[vlen - 1] == '\''))) {
            val[vlen - 1] = '\0';
            val++;
        }
        if (fields > 0 && !ar_sb_append(&json, &json_len, &json_cap, ",", 1)) {
            free(line);
            break;
        }
        bool added = ar_sb_append_json_string(&json, &json_len, &json_cap, key) &&
                     ar_sb_append(&json, &json_len, &json_cap, ":", 1) &&
                     ar_sb_append_json_string(&json, &json_len, &json_cap, val);
        free(line);
        if (!added) {
            break;
        }
        fields++;
    }
    if (fields == 0 || !ar_sb_append(&json, &json_len, &json_cap, "}", 1)) {
        free(json);
        return NULL;
    }
    csilk_json_t* obj = csilk_json_parse(json);
    free(json);
    if (!obj || !csilk_json_is_object(obj)) {
        if (obj) {
            csilk_json_free(obj);
        }
        return NULL;
    }
    return obj;
}


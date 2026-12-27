/**
 * @file schema_sanitize_util.c
 * @brief Small helpers for MCP schema sanitization: sensitive parameter name
 *        filtering, internal JSON Pointer resolution, null-branch detection and
 *        description whitespace/truncation cleanup.
 */
#include "services/ai/tools/schema_sanitize_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define SS_MAX_REF_LEN 1024
#define SS_TOKEN_MAX 256

bool
ai_schema_ss_branch_is_external_ref_only(const csilk_json_t* branch)
{
    if (!branch || !csilk_json_is_object(branch)) {
        return false;
    }
    const char* ref = csilk_json_get_string(branch, "$ref");
    if (!ref || !ref[0] || ref[0] == '#') {
        return false;
    }
    size_t n = csilk_json_object_size(branch);
    for (size_t i = 0; i < n; i++) {
        const char* k = csilk_json_object_key(branch, i);
        if (!k) {
            continue;
        }
        if (strcmp(k, "$ref") == 0 || strcmp(k, "description") == 0 || strcmp(k, "title") == 0) {
            continue;
        }
        return false;
    }
    return true;
}

bool
ai_schema_ss_is_sensitive_param(const char* key)
{
    if (!key || !key[0]) {
        return false;
    }
    char   norm[64];
    size_t n = 0;
    for (const char* p = key; *p && n + 1 < sizeof(norm); p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c)) {
            norm[n++] = (char)tolower(c);
        }
    }
    norm[n] = '\0';
    if (!norm[0]) {
        return false;
    }
    static const char* const k_sensitive[] = {
        "authorization",      "proxyauthorization", "cookie",
        "setcookie",          "xapikey",            "apikey",
        "xauthtoken",         "xaccesstoken",       "xcsrftoken",
        "xxsrftoken",         "wwwauthenticate",    "proxyauthenticate",
        "xsessionid",         "sessionid",          "xgoogapikey",
    };
    for (size_t i = 0; i < sizeof(k_sensitive) / sizeof(k_sensitive[0]); i++) {
        if (strcmp(norm, k_sensitive[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool
ss_unescape_token(const char* src, size_t len, char* out, size_t out_sz)
{
    size_t used = 0;
    for (size_t i = 0; i < len; i++) {
        char c = src[i];
        if (c == '~' && i + 1 < len) {
            if (src[i + 1] == '1') {
                c = '/';
                i++;
            } else if (src[i + 1] == '0') {
                c = '~';
                i++;
            }
        }
        if (used + 1 >= out_sz) {
            return false;
        }
        out[used++] = c;
    }
    out[used] = '\0';
    return true;
}

const csilk_json_t*
ai_schema_ss_resolve_ref(const csilk_json_t* root, const char* ref)
{
    if (!root || !ref || ref[0] != '#') {
        return NULL;
    }
    size_t rlen = strlen(ref);
    if (rlen > SS_MAX_REF_LEN) {
        return NULL;
    }
    const csilk_json_t* cur = root;
    if (rlen == 1) {
        return cur;
    }
    if (ref[1] != '/') {
        return NULL;
    }
    const char* p = ref + 2;
    while (*p && cur) {
        const char* slash = strchr(p, '/');
        size_t      len = slash ? (size_t)(slash - p) : strlen(p);
        char        token[SS_TOKEN_MAX];
        if (!ss_unescape_token(p, len, token, sizeof(token))) {
            return NULL;
        }
        if (csilk_json_is_object(cur)) {
            cur = csilk_json_get(cur, token);
        } else if (csilk_json_is_array(cur)) {
            size_t idx = 0;
            bool   ok = token[0] != '\0';
            for (const char* q = token; ok && *q; q++) {
                if (!isdigit((unsigned char)*q)) {
                    ok = false;
                    break;
                }
                if (idx > 100000) {
                    ok = false;
                    break;
                }
                idx = idx * 10 + (size_t)(*q - '0');
            }
            cur = ok ? csilk_json_array_get(cur, idx) : NULL;
        } else {
            return NULL;
        }
        if (!slash) {
            break;
        }
        p = slash + 1;
    }
    return cur;
}

bool
ai_schema_ss_branch_is_null(const csilk_json_t* branch)
{
    if (!branch) {
        return false;
    }
    if (csilk_json_is_null(branch)) {
        return true;
    }
    if (!csilk_json_is_object(branch)) {
        return false;
    }
    const csilk_json_t* c = csilk_json_get(branch, "const");
    if (c && csilk_json_is_null(c)) {
        return true;
    }
    const csilk_json_t* t = csilk_json_get(branch, "type");
    if (t) {
        if (csilk_json_is_string(t)) {
            const char* s = csilk_json_string_value(t);
            if (s && strcmp(s, "null") == 0) {
                return true;
            }
        } else if (csilk_json_is_array(t) && csilk_json_array_size(t) > 0) {
            bool all_null = true;
            for (size_t i = 0; i < csilk_json_array_size(t); i++) {
                const char* s = csilk_json_string_value(csilk_json_array_get(t, i));
                if (!s || strcmp(s, "null") != 0) {
                    all_null = false;
                    break;
                }
            }
            if (all_null) {
                return true;
            }
        }
    }
    const csilk_json_t* en = csilk_json_get(branch, "enum");
    if (en && csilk_json_is_array(en) && csilk_json_array_size(en) > 0) {
        bool all_null = true;
        for (size_t i = 0; i < csilk_json_array_size(en); i++) {
            if (!csilk_json_is_null(csilk_json_array_get(en, i))) {
                all_null = false;
                break;
            }
        }
        if (all_null) {
            return true;
        }
    }
    return false;
}

void
ai_schema_ss_clean_text(const char* src, size_t max_len, char* out, size_t out_sz)
{
    if (!out || out_sz == 0) {
        return;
    }
    out[0] = '\0';
    if (!src) {
        return;
    }
    size_t limit = max_len;
    if (limit > out_sz - 1) {
        limit = out_sz - 1;
    }
    size_t used = 0;
    bool   pending_space = false;
    bool   truncated = false;
    for (const char* p = src; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (isspace(c)) {
            if (used > 0) {
                pending_space = true;
            }
            continue;
        }
        if (pending_space) {
            if (used >= limit) {
                truncated = true;
                break;
            }
            out[used++] = ' ';
            pending_space = false;
        }
        if (used >= limit) {
            truncated = true;
            break;
        }
        out[used++] = (char)c;
    }
    if (truncated && limit >= 3) {
        out[limit - 3] = '.';
        out[limit - 2] = '.';
        out[limit - 1] = '.';
        used = limit;
    }
    out[used] = '\0';
}

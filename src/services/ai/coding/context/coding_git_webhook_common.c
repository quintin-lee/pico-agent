#include "services/ai/coding/context/coding_git_webhook_priv.h"

#include "csilk/core/primitives/hash.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void
coding_git_webhook_copy_str(char* dst, size_t cap, const char* src)
{
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, cap, "%s", src);
}

void
coding_git_webhook_copy_json_str(char*               dst,
                                 size_t              cap,
                                 const csilk_json_t* obj,
                                 const char*         key)
{
    const char* val = obj ? csilk_json_get_string(obj, key) : NULL;
    coding_git_webhook_copy_str(dst, cap, val);
}

const char*
coding_git_json_str_alias(const csilk_json_t* obj, const char* a, const char* b)
{
    if (!obj) {
        return NULL;
    }
    const char* v = csilk_json_get_string(obj, a);
    if (!v && b) {
        v = csilk_json_get_string(obj, b);
    }
    return v;
}

static bool
ascii_ci_equal(const char* a, const char* b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static bool
constant_time_eq(const char* a, size_t alen, const char* b, size_t blen)
{
    if (alen != blen) {
        return false;
    }
    unsigned char diff = 0;
    for (size_t i = 0; i < alen; i++) {
        diff |= (unsigned char)a[i] ^ (unsigned char)b[i];
    }
    return diff == 0;
}

static const char*
trim_span(const char* s, size_t* out_len)
{
    if (!s) {
        if (out_len) {
            *out_len = 0;
        }
        return s;
    }
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        len--;
    }
    if (out_len) {
        *out_len = len;
    }
    return s;
}

bool
coding_git_webhook_verify(coding_git_platform_t               platform,
                          const char*                         secret,
                          const coding_git_webhook_headers_t* headers,
                          const char*                         body,
                          size_t                              body_len)
{
    size_t      secret_len = 0;
    const char* secret_trim = trim_span(secret, &secret_len);
    if (secret_len == 0) {
        return true;
    }
    if (!headers) {
        return false;
    }
    if (platform == CODING_GIT_PLATFORM_GITHUB) {
        if (!headers->hub_signature_256) {
            return false;
        }
        size_t      sig_len = 0;
        const char* sig = trim_span(headers->hub_signature_256, &sig_len);
        const char* prefix = "sha256=";
        if (sig_len < strlen(prefix) || !ascii_ci_equal(sig, prefix, strlen(prefix))) {
            return false;
        }
        sig += strlen(prefix);
        sig_len -= strlen(prefix);
        const char* expect_hex = sig;
        size_t      expect_len = sig_len;
        while (expect_len > 0 && isspace((unsigned char)*expect_hex)) {
            expect_hex++;
            expect_len--;
        }
        while (expect_len > 0 && isspace((unsigned char)expect_hex[expect_len - 1])) {
            expect_len--;
        }
        uint8_t mac[32];
        csilk_hmac_sha256((const uint8_t*)secret_trim,
                          secret_len,
                          (const uint8_t*)(body ? body : ""),
                          body_len,
                          mac);
        static const char hex_digits[] = "0123456789abcdef";
        char              expected_hex[65];
        for (size_t i = 0; i < 32; i++) {
            expected_hex[i * 2] = hex_digits[(mac[i] >> 4) & 0x0F];
            expected_hex[i * 2 + 1] = hex_digits[mac[i] & 0x0F];
        }
        expected_hex[64] = '\0';
        if (expect_len != 64) {
            return false;
        }
        char normalized[64];
        for (size_t i = 0; i < 64; i++) {
            char ch = tolower((unsigned char)expect_hex[i]);
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
                return false;
            }
            normalized[i] = ch;
        }
        return constant_time_eq(normalized, 64, expected_hex, 64);
    }
    if (platform == CODING_GIT_PLATFORM_GITLAB) {
        if (!headers->gitlab_token) {
            return false;
        }
        size_t      tok_len = 0;
        const char* tok = trim_span(headers->gitlab_token, &tok_len);
        return constant_time_eq(tok, tok_len, secret_trim, secret_len);
    }
    if (platform == CODING_GIT_PLATFORM_GITEE) {
        if (!headers->gitee_token) {
            return false;
        }
        size_t      tok_len = 0;
        const char* tok = trim_span(headers->gitee_token, &tok_len);
        return constant_time_eq(tok, tok_len, secret_trim, secret_len);
    }
    return false;
}

bool
coding_git_event_is_bot(const coding_git_event_t* ev)
{
    if (!ev) {
        return false;
    }
    if (strcmp(ev->sender_user_type, "Bot") == 0) {
        return true;
    }
    size_t len = strlen(ev->sender_username);
    return len >= 5 && strcmp(ev->sender_username + len - 5, "[bot]") == 0;
}

void
coding_git_event_free(coding_git_event_t* ev)
{
    if (!ev) {
        return;
    }
    free(ev->title);
    free(ev->body_text);
    memset(ev, 0, sizeof(*ev));
}

static bool
keyword_match_ci(const char* body, const char* kw, size_t kw_len)
{
    if (!body || kw_len == 0) {
        return false;
    }
    size_t blen = strlen(body);
    if (kw_len > blen) {
        return false;
    }
    for (size_t i = 0; i + kw_len <= blen; i++) {
        bool ok = true;
        for (size_t j = 0; j < kw_len; j++) {
            unsigned char b = (unsigned char)body[i + j];
            unsigned char k = (unsigned char)kw[j];
            if (b < 128 && k < 128) {
                if (tolower(b) != tolower(k)) {
                    ok = false;
                    break;
                }
            } else if (b != k) {
                ok = false;
                break;
            }
        }
        if (ok) {
            return true;
        }
    }
    return false;
}

bool
coding_git_trigger_matches(const char* body, const char* raw_keywords)
{
    if (!raw_keywords) {
        return true;
    }
    const char* s = raw_keywords;
    bool        any_keyword = false;
    while (*s) {
        /* Skip delimiters: ASCII , | \n \r and UTF-8 full-width ， ｜. */
        while (*s) {
            if (*s == ',' || *s == '|' || *s == '\n' || *s == '\r') {
                s++;
            } else if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBC &&
                       (unsigned char)s[2] == 0x8C) {
                s += 3;
            } else if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBD &&
                       (unsigned char)s[2] == 0x9C) {
                s += 3;
            } else {
                break;
            }
        }
        if (!*s) {
            break;
        }
        const char* start = s;
        while (*s) {
            if (*s == ',' || *s == '|' || *s == '\n' || *s == '\r') {
                break;
            }
            if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBC &&
                (unsigned char)s[2] == 0x8C) {
                break;
            }
            if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBD &&
                (unsigned char)s[2] == 0x9C) {
                break;
            }
            s++;
        }
        const char* end = s;
        while (start < end && isspace((unsigned char)*start)) {
            start++;
        }
        while (end > start && isspace((unsigned char)end[-1])) {
            end--;
        }
        if (end > start) {
            any_keyword = true;
            if (keyword_match_ci(body ? body : "", start, (size_t)(end - start))) {
                return true;
            }
        }
    }
    return !any_keyword;
}

void
coding_git_webhook_derive_html_url(coding_git_platform_t platform,
                                   const char*           repo,
                                   bool                  is_pr,
                                   int64_t               number,
                                   char*                 out,
                                   size_t                cap)
{
    if (!out || cap == 0 || !repo || !repo[0] || number <= 0) {
        return;
    }
    if (platform == CODING_GIT_PLATFORM_GITLAB) {
        snprintf(out,
                 cap,
                 "https://gitlab.com/%s/-/%s/%lld",
                 repo,
                 is_pr ? "merge_requests" : "issues",
                 (long long)number);
    } else if (platform == CODING_GIT_PLATFORM_GITEE) {
        snprintf(out,
                 cap,
                 "https://gitee.com/%s/%s/%lld",
                 repo,
                 is_pr ? "pulls" : "issues",
                 (long long)number);
    } else {
        snprintf(out,
                 cap,
                 "https://github.com/%s/%s/%lld",
                 repo,
                 is_pr ? "pull" : "issues",
                 (long long)number);
    }
}

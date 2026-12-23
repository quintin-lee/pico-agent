#include "services/ai/model/vision.h"
#include "services/ai/tools/mask.h"
#include "csilk/csilk.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static size_t
match_currency_prefix(const char* s)
{
    /* UTF-8 '¥' = C2 A5, '€' = E2 82 AC, '£' = C2 A3, ASCII '$' */
    if ((unsigned char)s[0] == '$') {
        return 1;
    }
    if ((unsigned char)s[0] == 0xC2 &&
        ((unsigned char)s[1] == 0xA5 || (unsigned char)s[1] == 0xA3)) {
        return 2;
    }
    if ((unsigned char)s[0] == 0xE2 && (unsigned char)s[1] == 0x82 && (unsigned char)s[2] == 0xAC) {
        return 3;
    }
    static const char* const k_codes[] = {"CNY", "RMB", "USD", "HKD", "EUR", "JPY", "GBP", NULL};
    for (int i = 0; k_codes[i]; i++) {
        if (strncasecmp(s, k_codes[i], 3) == 0 && !isalpha((unsigned char)s[3])) {
            return 3;
        }
    }
    return 0;
}

static char*
redact_ratio_only_vision_text(const char* text)
{
    if (!text) {
        return NULL;
    }
    static const char kMask[] = "[REDACTED]";
    size_t            mlen = strlen(kMask);
    size_t            slen = strlen(text);
    size_t            cap = slen * 2 + 32;
    char*             out = (char*)malloc(cap);
    if (!out) {
        return NULL;
    }

    size_t i = 0, o = 0;
    while (i < slen) {
        /* 1. Currency symbols/currency prefixes + numbers (e.g. ¥123.45 / $5,000 / CNY 800) */
        size_t cpre = match_currency_prefix(text + i);
        if (cpre > 0) {
            size_t j = i + cpre;
            while (j < slen && text[j] == ' ') {
                j++;
            }
            if (j < slen && isdigit((unsigned char)text[j])) {
                while (j < slen &&
                       (isdigit((unsigned char)text[j]) || text[j] == ',' || text[j] == '.')) {
                    j++;
                }
                if (o + mlen + 1 >= cap) {
                    cap *= 2;
                    char* nbuf = (char*)realloc(out, cap);
                    if (!nbuf) {
                        free(out);
                        return NULL;
                    }
                    out = nbuf;
                }
                memcpy(out + o, kMask, mlen);
                o += mlen;
                i = j;
                continue;
            }
        }

        /* 2. Integers, decimals or amounts with units (yuan/10k yuan/100M yuan/shares/lots) (excluding dates YYYY-MM-DD, times HH:MM and percentages XX.X%) */
        if (isdigit((unsigned char)text[i])) {
            bool prev_date_or_time =
                (i > 0 && (text[i - 1] == '/' || text[i - 1] == ':')) ||
                (i >= 2 && text[i - 1] == '-' && isdigit((unsigned char)text[i - 2]));
            bool prev_alnum =
                (i > 0 && (isdigit((unsigned char)text[i - 1]) ||
                           isalpha((unsigned char)text[i - 1]) || text[i - 1] == '.'));
            if (!prev_date_or_time && !prev_alnum) {
                size_t j = i;
                while (j < slen &&
                       (isdigit((unsigned char)text[j]) || text[j] == ',' || text[j] == '.')) {
                    j++;
                }
                bool is_pct = (j < slen && text[j] == '%');
                bool next_date_or_time =
                    (j < slen && (text[j] == '-' || text[j] == '/' || text[j] == ':'));
                if (!is_pct && !next_date_or_time) {
                    static const char* const k_units[] = {
                        "10k yuan", "100M yuan", "yuan", "10k", "100M", "shares", "units", "lots", "entries", NULL};
                    size_t end = j;
                    for (int u = 0; k_units[u]; u++) {
                        size_t ulen = strlen(k_units[u]);
                        if (j + ulen <= slen && memcmp(text + j, k_units[u], ulen) == 0) {
                            end = j + ulen;
                            break;
                        }
                    }
                    if (o + mlen + 1 >= cap) {
                        cap *= 2;
                        char* nbuf = (char*)realloc(out, cap);
                        if (!nbuf) {
                            free(out);
                            return NULL;
                        }
                        out = nbuf;
                    }
                    memcpy(out + o, kMask, mlen);
                    o += mlen;
                    i = end;
                    continue;
                }
            }
        }

        if (o + 2 >= cap) {
            cap *= 2;
            char* nbuf = (char*)realloc(out, cap);
            if (!nbuf) {
                free(out);
                return NULL;
            }
            out = nbuf;
        }
        out[o++] = text[i++];
    }
    out[o] = '\0';
    return out;
}

char*
ai_vision_sanitize_output_text(const char* raw_text, ai_privacy_mode_t privacy_mode)
{
    if (!raw_text) {
        return NULL;
    }
    char* masked = ai_mask_tool_result_ex("vision_analysis", raw_text, privacy_mode);
    if (!masked) {
        return NULL;
    }
    if (privacy_mode == AI_PRIVACY_RATIO_ONLY) {
        char* redacted = redact_ratio_only_vision_text(masked);
        free(masked);
        return redacted;
    }
    return masked;
}

static char*
append_str_piece(char* buf, size_t* len, size_t* cap, const char* piece, bool add_newline)
{
    if (!piece || !piece[0]) {
        return buf;
    }
    size_t plen = strlen(piece);
    size_t extra = (*len > 0 && add_newline) ? 1 : 0;
    size_t need = *len + extra + plen + 1;
    if (need > *cap) {
        size_t ncap = (*cap == 0) ? 512 : *cap * 2;
        while (ncap < need) {
            ncap *= 2;
        }
        char* nbuf = realloc(buf, ncap);
        if (!nbuf) {
            return buf;
        }
        buf = nbuf;
        *cap = ncap;
    }
    if (extra) {
        buf[(*len)++] = '\n';
    }
    memcpy(buf + *len, piece, plen);
    *len += plen;
    buf[*len] = '\0';
    return buf;
}

static char*
extract_text_from_parts_array(const csilk_json_t* parts)
{
    if (!parts || !csilk_json_is_array(parts)) {
        return NULL;
    }
    char*  out = NULL;
    size_t len = 0;
    size_t cap = 0;
    size_t n = csilk_json_array_size(parts);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* item = csilk_json_array_get(parts, i);
        if (!item) {
            continue;
        }
        const char* ptype = csilk_json_get_string(item, "type");
        if (ptype && strcmp(ptype, "text") != 0) {
            continue;
        }
        const char* txt = csilk_json_get_string(item, "text");
        if (txt && txt[0]) {
            out = append_str_piece(out, &len, &cap, txt, true);
        }
    }
    if (!out || len == 0) {
        free(out);
        return NULL;
    }
    return out;
}

char*
ai_vision_extract_response_text(const char* driver, const char* resp_json)
{
    if (!resp_json || !resp_json[0]) {
        return NULL;
    }
    csilk_json_t* root = csilk_json_parse(resp_json);
    if (!root) {
        return NULL;
    }

    char* result = NULL;
    if (driver && strcmp(driver, "anthropic") == 0) {
        const csilk_json_t* content_arr = csilk_json_get(root, "content");
        result = extract_text_from_parts_array(content_arr);
    } else {
        const csilk_json_t* choices = csilk_json_get(root, "choices");
        if (choices && csilk_json_is_array(choices) && csilk_json_array_size(choices) > 0) {
            const csilk_json_t* choice0 = csilk_json_array_get(choices, 0);
            const csilk_json_t* msg = choice0 ? csilk_json_get(choice0, "message") : NULL;
            const csilk_json_t* content = msg ? csilk_json_get(msg, "content") : NULL;
            if (content) {
                if (csilk_json_is_string(content)) {
                    const char* s = csilk_json_string_value(content);
                    if (s && s[0]) {
                        result = strdup(s);
                    }
                } else if (csilk_json_is_array(content)) {
                    result = extract_text_from_parts_array(content);
                }
            }
        }
    }

    csilk_json_free(root);
    return result;
}

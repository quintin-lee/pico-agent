/**
 * @file coding_compact_summary_quality.c
 * @brief Quality gate for LLM compaction summaries: reject degenerate output
 *        and require substantive coverage of the prompt's core headings.
 */
#include "services/ai/coding/compact/coding_compact_priv.h"

#include <ctype.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>

#define QUALITY_MAX_TOKENS 128

static bool
quality_is_body_char(unsigned char c)
{
    return isalnum(c) || c >= 0x80;
}

static uint64_t
quality_hash_token(const char* s, size_t n)
{
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c - 'A' + 'a');
        }
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

static bool
quality_has_refusal(const char* body)
{
    static const char* const k_refusals[] = {
        "i'm sorry",           "i am sorry",       "as an ai",
        "no summary",          "unable to summarize", "cannot summarize",
        "nothing to summarize", "lorem ipsum",
    };
    for (size_t i = 0; i < sizeof(k_refusals) / sizeof(k_refusals[0]); i++) {
        if (strcasestr(body, k_refusals[i]) != NULL) {
            return true;
        }
    }
    return false;
}

bool
coding_compact_summary_is_degenerate(const char* body)
{
    if (!body) {
        return true;
    }
    while (*body == ' ' || *body == '\t' || *body == '\n' || *body == '\r') {
        body++;
    }
    size_t len = strlen(body);
    while (len > 0 && (body[len - 1] == ' ' || body[len - 1] == '\t' ||
                       body[len - 1] == '\n' || body[len - 1] == '\r')) {
        len--;
    }
    if (len < 20) {
        return true;
    }
    if (quality_has_refusal(body)) {
        return true;
    }

    uint64_t seen[QUALITY_MAX_TOKENS];
    size_t   seen_n = 0;
    size_t   tokens = 0;
    size_t   body_chars = 0;
    size_t   token_len = 0;
    char     token[40];
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)body[i];
        if (quality_is_body_char(c)) {
            body_chars++;
            if (token_len + 1 < sizeof(token)) {
                token[token_len++] = (char)c;
            } else if (token_len == sizeof(token) - 1) {
                token_len++; /* mark overflow so token is still finalized */
            }
        } else if (token_len > 0) {
            if (token_len >= 2) {
                size_t n = token_len < sizeof(token) - 1 ? token_len : sizeof(token) - 1;
                uint64_t h = quality_hash_token(token, n);
                tokens++;
                bool found = false;
                for (size_t k = 0; k < seen_n; k++) {
                    if (seen[k] == h) {
                        found = true;
                        break;
                    }
                }
                if (!found && seen_n < QUALITY_MAX_TOKENS) {
                    seen[seen_n++] = h;
                }
            }
            token_len = 0;
        }
    }
    if (token_len >= 2) {
        size_t n = token_len < sizeof(token) - 1 ? token_len : sizeof(token) - 1;
        uint64_t h = quality_hash_token(token, n);
        tokens++;
        bool found = false;
        for (size_t k = 0; k < seen_n; k++) {
            if (seen[k] == h) {
                found = true;
                break;
            }
        }
        if (!found && seen_n < QUALITY_MAX_TOKENS) {
            seen[seen_n++] = h;
        }
    }

    if (body_chars < 20) {
        return true;
    }
    if (tokens >= 20 && seen_n * 5 < tokens * 2) {
        return true;
    }
    if (tokens > 0 && seen_n < 8 && body_chars >= 80) {
        return true;
    }
    return false;
}

static unsigned
quality_match_heading(const char* text, size_t len)
{
    char line[256];
    if (len >= sizeof(line)) {
        len = sizeof(line) - 1;
    }
    memcpy(line, text, len);
    line[len] = '\0';

    char* p = line;
    while (*p == ' ' || *p == '\t' || *p == '\r') {
        p++;
    }
    while (*p == '#' || *p == '*' || *p == '_') {
        p++;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    while (isdigit((unsigned char)*p)) {
        p++;
    }
    if (*p == '.' || *p == ')' || *p == ':') {
        p++;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    size_t plen = strlen(p);
    while (plen > 0 && (p[plen - 1] == ' ' || p[plen - 1] == '\t' || p[plen - 1] == '\r' ||
                        p[plen - 1] == '*' || p[plen - 1] == '_' || p[plen - 1] == ':')) {
        p[--plen] = '\0';
    }
    if (!p[0]) {
        return 0;
    }
    unsigned mask = 0;
    if (strcasestr(p, "primary request") || strcasestr(p, "user intent") ||
        strcasestr(p, "user request")) {
        mask |= 1u << 0;
    }
    if (strcasestr(p, "key decisions") || strcasestr(p, "decisions") ||
        strcasestr(p, "constraints")) {
        mask |= 1u << 1;
    }
    if (strcasestr(p, "files") || strcasestr(p, "code changes")) {
        mask |= 1u << 2;
    }
    if (strcasestr(p, "errors") || strcasestr(p, "verification") || strcasestr(p, "fixes")) {
        mask |= 1u << 3;
    }
    if (strcasestr(p, "active plan") || strcasestr(p, "pending")) {
        mask |= 1u << 4;
    }
    if (strcasestr(p, "current state") || strcasestr(p, "next step")) {
        mask |= 1u << 5;
    }
    return mask;
}

bool
coding_compact_summary_passes_quality_check(const char* body)
{
    if (coding_compact_summary_is_degenerate(body)) {
        return false;
    }
    unsigned    mask = 0;
    size_t      content_chars = 0;
    const char* p = body;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        const char* line = p;
        while (len > 0 && (*line == ' ' || *line == '\t' || *line == '\r')) {
            line++;
            len--;
        }
        if (len >= 2 && (line[0] == '#' || (line[0] == '*' && line[1] == '*') ||
                         line[0] == '_')) {
            mask |= quality_match_heading(line, len);
        } else {
            for (size_t i = 0; i < len; i++) {
                unsigned char c = (unsigned char)line[i];
                if (c != ' ' && c != '\t' && c != '\r' && c != '#' && c != '*' && c != '-') {
                    content_chars++;
                }
            }
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    int sections = 0;
    for (unsigned bits = mask; bits; bits &= bits - 1) {
        sections++;
    }
    if (sections < 3 || content_chars < 80) {
        return false;
    }
    if ((mask & ((1u << 0) | (1u << 5))) == 0) {
        return false;
    }
    return true;
}

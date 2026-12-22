#include "domain/notification/rules.h"
#include <string.h>

bool
mf_notification_rule_valid_category(const char* category)
{
    if (!category || !category[0]) {
        return false;
    }
    return strcmp(category, "scheduler") == 0 || strcmp(category, "market_pulse") == 0 ||
           strcmp(category, "insight") == 0 || strcmp(category, "dca") == 0 ||
           strcmp(category, "task") == 0 || strcmp(category, "ledger") == 0 ||
           strcmp(category, "system") == 0;
}

bool
mf_notification_rule_valid_severity(const char* severity)
{
    if (!severity || !severity[0]) {
        return false;
    }
    return strcmp(severity, "info") == 0 || strcmp(severity, "success") == 0 ||
           strcmp(severity, "warning") == 0 || strcmp(severity, "error") == 0;
}

bool
mf_notification_rule_valid_action_url(const char* action_url)
{
    if (!action_url || !action_url[0]) {
        return true;
    }
    size_t len = strlen(action_url);
    if (len > 255) {
        return false;
    }
    if (action_url[0] != '/' || action_url[1] == '/') {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)action_url[i];
        if (c < 0x20 || c == 0x7f || c == '\\') {
            return false;
        }
    }
    return true;
}

void
mf_notification_rule_sanitize_text(const char* src, char* out, size_t cap, size_t max_bytes)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!src || !src[0]) {
        return;
    }
    size_t limit = cap - 1;
    if (max_bytes < limit) {
        limit = max_bytes;
    }
    size_t slen = strlen(src);
    if (slen <= limit) {
        memcpy(out, src, slen);
        out[slen] = '\0';
        return;
    }
    /* 回退到完整 UTF-8 字符边界，避免截断多字节序列 */
    size_t cut = limit;
    while (cut > 0 && (((unsigned char)src[cut] & 0xC0) == 0x80)) {
        cut--;
    }
    memcpy(out, src, cut);
    out[cut] = '\0';
}

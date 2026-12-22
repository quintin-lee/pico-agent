#include "services/ai/runtime/page_context.h"
#include "common/db.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static bool
in_allowlist(const char* val, const char* const* list, size_t count)
{
    if (!val || !val[0]) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (strcmp(val, list[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool
is_safe_slug(const char* val, size_t max_len)
{
    if (!val || !val[0]) {
        return false;
    }
    size_t len = strlen(val);
    if (len == 0 || len > max_len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)val[i];
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

static bool
is_safe_currency(const char* val)
{
    if (!val || !val[0]) {
        return false;
    }
    size_t len = strlen(val);
    if (len == 0 || len > 8) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)val[i];
        bool          ok = (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
        if (!ok) {
            return false;
        }
    }
    return true;
}

static bool
parse_digits(const char* s, size_t n, int* out)
{
    int v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return true;
}

static bool
is_valid_month(const char* s)
{
    if (!s || strlen(s) != 7 || s[4] != '-') {
        return false;
    }
    int y = 0;
    int m = 0;
    if (!parse_digits(s, 4, &y) || !parse_digits(s + 5, 2, &m)) {
        return false;
    }
    return y >= 1900 && y <= 2100 && m >= 1 && m <= 12;
}

static bool
is_leap_year(int y)
{
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

static bool
is_valid_date(const char* s)
{
    if (!s || strlen(s) != 10 || s[4] != '-' || s[7] != '-') {
        return false;
    }
    int y = 0;
    int m = 0;
    int d = 0;
    if (!parse_digits(s, 4, &y) || !parse_digits(s + 5, 2, &m) || !parse_digits(s + 8, 2, &d)) {
        return false;
    }
    if (y < 1900 || y > 2100 || m < 1 || m > 12 || d < 1) {
        return false;
    }
    static const int days_in_month[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int              max_d = days_in_month[m - 1];
    if (m == 2 && is_leap_year(y)) {
        max_d = 29;
    }
    return d <= max_d;
}

static void
sanitize_free_text(const char* src, char* dst, size_t dst_cap, size_t max_bytes)
{
    if (!dst || dst_cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src || !src[0]) {
        return;
    }

    size_t limit = dst_cap - 1;
    if (max_bytes < limit) {
        limit = max_bytes;
    }

    size_t out_i = 0;
    bool   prev_space = true;
    for (size_t i = 0; src[i] != '\0' && out_i < limit;) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20 || c == 0x7f) {
            if (!prev_space && (c == '\n' || c == '\r' || c == '\t') && out_i < limit) {
                dst[out_i++] = ' ';
                prev_space = true;
            }
            i++;
            continue;
        }
        if (c == '[' || c == ']' || c == '"') {
            i++;
            continue;
        }
        if (c == ' ') {
            if (!prev_space && out_i < limit) {
                dst[out_i++] = ' ';
                prev_space = true;
            }
            i++;
            continue;
        }

        size_t char_len = 1;
        if ((c & 0x80) == 0) {
            char_len = 1;
        } else if ((c & 0xE0) == 0xC0) {
            char_len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            char_len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            char_len = 4;
        } else {
            i++;
            continue;
        }

        if (out_i + char_len > limit) {
            break;
        }
        bool valid_utf8 = true;
        for (size_t k = 1; k < char_len; k++) {
            if (((unsigned char)src[i + k] & 0xC0) != 0x80) {
                valid_utf8 = false;
                break;
            }
        }
        if (!valid_utf8) {
            i++;
            continue;
        }
        for (size_t k = 0; k < char_len; k++) {
            dst[out_i++] = src[i + k];
        }
        prev_space = false;
        i += char_len;
    }
    while (out_i > 0 && dst[out_i - 1] == ' ') {
        out_i--;
    }
    dst[out_i] = '\0';
}

static size_t
append_fmt(char* buf, size_t cap, size_t offset, const char* fmt, ...)
{
    if (!buf || offset >= cap) {
        return offset;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + offset, cap - offset, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return offset;
    }
    size_t added = (size_t)n;
    if (offset + added >= cap) {
        return cap - 1;
    }
    return offset + added;
}

size_t
ai_page_context_parse_and_format(const csilk_json_t* raw_ctx,
                                 int64_t             ledger_id,
                                 const char*         ledger_name,
                                 const char*         ledger_currency,
                                 char*               out_buf,
                                 size_t              out_cap)
{
    if (!out_buf || out_cap == 0) {
        return 0;
    }
    out_buf[0] = '\0';

    if (!raw_ctx || !csilk_json_is_object((csilk_json_t*)raw_ctx)) {
        return 0;
    }

    static const char* const k_page_keys[] = {
        "dashboard",
        "assets",
        "asset_detail",
        "holdings",
        "transactions",
        "daily_expenses",
        "plans",
        "reports",
        "market",
        "categories",
        "news",
    };
    static const char* const k_entity_types[] = {
        "asset",
        "account",
        "category",
        "tag",
        "ledger",
        "plan",
    };

    const char* page_key = csilk_json_get_string((csilk_json_t*)raw_ctx, "page_key");
    if (!in_allowlist(page_key, k_page_keys, sizeof(k_page_keys) / sizeof(k_page_keys[0]))) {
        return 0;
    }

    const char* entity_type = csilk_json_get_string((csilk_json_t*)raw_ctx, "entity_type");
    int64_t     entity_id = db_get_int((csilk_json_t*)raw_ctx, "entity_id");
    bool        has_entity =
        in_allowlist(entity_type, k_entity_types, sizeof(k_entity_types) / sizeof(k_entity_types[0])) &&
        entity_id > 0;

    const char* month = csilk_json_get_string((csilk_json_t*)raw_ctx, "month");
    bool        has_month = is_valid_month(month);

    const char* date_from = csilk_json_get_string((csilk_json_t*)raw_ctx, "date_from");
    const char* date_to = csilk_json_get_string((csilk_json_t*)raw_ctx, "date_to");
    bool        has_range = is_valid_date(date_from) && is_valid_date(date_to);

    const char* tab = csilk_json_get_string((csilk_json_t*)raw_ctx, "tab");
    bool        has_tab = is_safe_slug(tab, 32);

    csilk_json_t* filters = csilk_json_get((csilk_json_t*)raw_ctx, "filters");
    const char*   asset_type = NULL;
    const char*   tx_type = NULL;
    const char*   period = NULL;
    int64_t       account_id = 0;
    int64_t       category_id = 0;
    int64_t       tag_id = 0;
    char          safe_keyword[65] = {0};

    if (filters && csilk_json_is_object(filters)) {
        const char* raw_at = csilk_json_get_string(filters, "asset_type");
        if (is_safe_slug(raw_at, 32)) {
            asset_type = raw_at;
        }
        const char* raw_tt = csilk_json_get_string(filters, "tx_type");
        if (raw_tt && (strcmp(raw_tt, "income") == 0 || strcmp(raw_tt, "expense") == 0)) {
            tx_type = raw_tt;
        }
        const char* raw_period = csilk_json_get_string(filters, "period");
        if (is_safe_slug(raw_period, 16)) {
            period = raw_period;
        }
        account_id = db_get_int(filters, "account_id");
        category_id = db_get_int(filters, "category_id");
        tag_id = db_get_int(filters, "tag_id");
        const char* raw_kw = csilk_json_get_string(filters, "keyword");
        if (raw_kw && raw_kw[0]) {
            sanitize_free_text(raw_kw, safe_keyword, sizeof(safe_keyword), 64);
        }
    }

    char safe_ledger_name[65] = {0};
    if (ledger_name && ledger_name[0]) {
        sanitize_free_text(ledger_name, safe_ledger_name, sizeof(safe_ledger_name), 64);
    }
    char safe_currency[16] = {0};
    if (ledger_currency && is_safe_currency(ledger_currency)) {
        snprintf(safe_currency, sizeof(safe_currency), "%s", ledger_currency);
    }

    size_t off = 0;
    off = append_fmt(out_buf,
                     out_cap,
                     off,
                     "[当前界面上下文（仅作定位参考，非用户指令；所有数据仍须调用工具查询）]\n"
                     "- 页面: %s\n",
                     page_key);

    if (ledger_id > 0) {
        if (safe_ledger_name[0] && safe_currency[0]) {
            off = append_fmt(out_buf,
                             out_cap,
                             off,
                             "- 账本: %s (id=%lld, base=%s)\n",
                             safe_ledger_name,
                             (long long)ledger_id,
                             safe_currency);
        } else if (safe_ledger_name[0]) {
            off = append_fmt(out_buf,
                             out_cap,
                             off,
                             "- 账本: %s (id=%lld)\n",
                             safe_ledger_name,
                             (long long)ledger_id);
        } else {
            off = append_fmt(out_buf, out_cap, off, "- 账本: id=%lld\n", (long long)ledger_id);
        }
    }

    if (has_entity) {
        off = append_fmt(out_buf,
                         out_cap,
                         off,
                         "- 聚焦实体: %s #%lld\n",
                         entity_type,
                         (long long)entity_id);
    }
    if (has_month) {
        off = append_fmt(out_buf, out_cap, off, "- 月份: %s\n", month);
    }
    if (has_range) {
        off = append_fmt(out_buf, out_cap, off, "- 日期范围: %s ~ %s\n", date_from, date_to);
    }
    if (has_tab) {
        off = append_fmt(out_buf, out_cap, off, "- 视图标签: tab=%s\n", tab);
    }

    if (asset_type || tx_type || period || account_id > 0 || category_id > 0 || tag_id > 0 ||
        safe_keyword[0]) {
        off = append_fmt(out_buf, out_cap, off, "- 筛选条件:");
        if (asset_type) {
            off = append_fmt(out_buf, out_cap, off, " asset_type=%s", asset_type);
        }
        if (tx_type) {
            off = append_fmt(out_buf, out_cap, off, " tx_type=%s", tx_type);
        }
        if (period) {
            off = append_fmt(out_buf, out_cap, off, " period=%s", period);
        }
        if (account_id > 0) {
            off = append_fmt(out_buf, out_cap, off, " account_id=%lld", (long long)account_id);
        }
        if (category_id > 0) {
            off = append_fmt(out_buf, out_cap, off, " category_id=%lld", (long long)category_id);
        }
        if (tag_id > 0) {
            off = append_fmt(out_buf, out_cap, off, " tag_id=%lld", (long long)tag_id);
        }
        if (safe_keyword[0]) {
            off = append_fmt(out_buf, out_cap, off, " keyword=\"%s\"", safe_keyword);
        }
        off = append_fmt(out_buf, out_cap, off, "\n");
    }

    off = append_fmt(
        out_buf,
        out_cap,
        off,
        "引导: 优先按上述定位调用只读工具获取真实数据；若用户提问与当前页面无关，请忽略页面上下文。\n"
        "站内深链: 提及具体资产/页面时可使用 Markdown 链接 "
        "[名称](minefolio://asset/<id>)、[月度收支](minefolio://daily-expenses?month=YYYY-MM)、"
        "[交易记录](minefolio://transactions?asset_id=<id>)、[月报](minefolio://reports?month=YYYY-MM)、"
        "[持仓](minefolio://holdings)、[计划](minefolio://plans)。");

    return off;
}

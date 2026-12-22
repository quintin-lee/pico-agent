#include "services/ai/tools/mask.h"
#include "csilk/csilk.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* --------------------------------------------------------------------------
 * 键名策略
 * -------------------------------------------------------------------------- */

/* 身份键：从回灌 LLM 的结果中丢弃 */
#include "mask_internal.h"

static bool
key_is_ratio_only_dropped(const char* k)
{
    if (!k || !k[0]) {
        return false;
    }
    if (key_is_amount(k)) {
        return true;
    }
    static const char* side_channels[] = {
        "quantity",
        "qty",
        "shares",
        "holding_quantity",
        "avg_buy_price",
        "buy_price",
        "cost_price",
        "price_per_unit",
        "net_value",
        "monthly_limit",
        "budget_limit",
        "suggested_daily_limit",
    };
    for (size_t i = 0; i < sizeof(side_channels) / sizeof(side_channels[0]); ++i) {
        if (strcasecmp(k, side_channels[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool
extract_array_elem_primary_value(const csilk_json_t* elem, double* out_val)
{
    if (!elem || !csilk_json_is_object(elem)) {
        return false;
    }
    static const char* value_keys[] = {
        "current_value",
        "market_value",
        "balance",
        "amount",
        "expected_amount",
        "spent_amount",
        "total_value",
        "value",
    };
    for (size_t i = 0; i < sizeof(value_keys) / sizeof(value_keys[0]); ++i) {
        const csilk_json_t* fv = csilk_json_get(elem, value_keys[i]);
        if (fv && csilk_json_is_number(fv)) {
            double v = csilk_json_number_value(fv);
            if (isfinite(v)) {
                *out_val = v;
                return true;
            }
        } else if (fv && csilk_json_is_string(fv)) {
            const char* s = csilk_json_string_value(fv);
            if (s && s[0]) {
                char*  end = NULL;
                double v = strtod(s, &end);
                while (end && (*end == ' ' || *end == '\t')) {
                    end++;
                }
                if (end && end != s && *end == '\0' && isfinite(v)) {
                    *out_val = v;
                    return true;
                }
            }
        }
    }
    return false;
}

static double
scan_array_ratio_total(const csilk_json_t* arr, bool* out_should_inject)
{
    *out_should_inject = false;
    if (!arr || !csilk_json_is_array(arr)) {
        return 0.0;
    }
    size_t n = csilk_json_array_size(arr);
    if (n == 0) {
        return 0.0;
    }
    size_t obj_count = 0;
    size_t with_weight = 0;
    double pos_sum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const csilk_json_t* elem = csilk_json_array_get(arr, i);
        if (!elem || !csilk_json_is_object(elem)) {
            continue;
        }
        obj_count++;
        if (csilk_json_get(elem, "weight_pct") || csilk_json_get(elem, "share_pct")) {
            with_weight++;
            continue;
        }
        double val = 0.0;
        if (extract_array_elem_primary_value(elem, &val) && val > 0.0) {
            pos_sum += val;
        }
    }
    if (obj_count > 0 && with_weight == 0 && pos_sum > 0.0) {
        *out_should_inject = true;
        return pos_sum;
    }
    return 0.0;
}

/* --------------------------------------------------------------------------
 * 金额量化：1 位有效数字（数量级化）
 * -------------------------------------------------------------------------- */

static double
quantize_amount(double v)
{
    if (!isfinite(v) || v == 0.0) {
        return v;
    }
    double a = fabs(v);
    double p = pow(10.0, floor(log10(a)));
    double q = round(a / p) * p;
    return (v < 0.0) ? -q : q;
}

/* --------------------------------------------------------------------------
 * PII 文本脱敏（等长掩码）
 * -------------------------------------------------------------------------- */

/* 邮箱：保留 local part 首字符，其余（含 @ 后域名）掩码 */
static void
mask_emails(char* s, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        if (s[i] != '@') {
            continue;
        }
        /* 向前回溯 local part */
        size_t j = i;
        while (j > 0 && (isalnum((unsigned char)s[j - 1]) || s[j - 1] == '.' || s[j - 1] == '_' ||
                         s[j - 1] == '%' || s[j - 1] == '+' || s[j - 1] == '-')) {
            --j;
        }
        if (i - j < 2) {
            continue; /* 至少 2 个字符才判定为邮箱 */
        }
        /* @ 后首字符须为字母数字 */
        if (i + 1 < len && !isalnum((unsigned char)s[i + 1])) {
            continue;
        }
        for (size_t k = j + 1; k < i; ++k) {
            s[k] = '*';
        }
    }
}

/* 数字串：银行卡 / 手机 / 身份证（等长掩码，保留长度） */
static void
mask_digit_runs(char* s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        if (!isdigit((unsigned char)s[i])) {
            ++i;
            continue;
        }
        /* 收集数字组：允许空格 / 短横作组间分隔，小数点不作为分隔 */
        size_t start = i;
        int    groups[8];
        int    group_count = 0;
        int    digits = 0;
        for (;;) {
            if (i < len && isdigit((unsigned char)s[i])) {
                int group_len = 0;
                while (i < len && isdigit((unsigned char)s[i])) {
                    ++i;
                    ++group_len;
                    ++digits;
                }
                if (group_count < 8) {
                    groups[group_count] = group_len;
                }
                ++group_count;
            }
            /* 组间分隔符：仅当其后紧跟数字组时才算分隔 */
            if (i < len && (s[i] == ' ' || s[i] == '-') && i + 1 < len &&
                isdigit((unsigned char)s[i + 1])) {
                ++i;
                continue;
            }
            break;
        }
        size_t span = i - start;

        int    g = group_count;
        size_t d = (size_t)digits;

        /* 判定（优先级：身份证 > 手机 > 银行卡） */
        bool has_x = false;
        if (i < len && (s[i] == 'X' || s[i] == 'x')) {
            has_x = true;
        }
        bool is_id = (g == 1 && d == 18) || (g == 1 && d == 17 && has_x);
        bool is_phone = (g == 1 && d == 11 && s[start] == '1' && start + 1 < len &&
                         s[start + 1] >= '3' && s[start + 1] <= '9');
        bool is_card = false;
        if (!is_id && !is_phone && d >= 13 && d <= 19) {
            if (g == 1) {
                is_card = true;
            } else if (g >= 4) {
                is_card = true;
                for (int k = 0; k < g; ++k) {
                    if (groups[k] != 4) {
                        is_card = false;
                        break;
                    }
                }
            }
        }

        if (is_id || is_phone || is_card) {
            int keep_head, keep_tail;
            if (is_id) {
                keep_head = 6;
                keep_tail = 4;
            } else if (is_phone) {
                keep_head = 3;
                keep_tail = 4;
            } else {
                keep_head = 0;
                keep_tail = 4;
            }
            int visible = (int)d + (is_id && has_x ? 1 : 0); /* 可被掩码的字符数 */
            int lo = keep_head;
            int hi = visible - keep_tail;
            if (hi < lo) {
                hi = lo;
            }
            int idx = 0;
            for (size_t p = start; p < start + span && p < len; ++p) {
                bool is_maskable = isdigit((unsigned char)s[p]);
                if (is_id && has_x && idx == (int)d) {
                    is_maskable = (s[p] == 'X' || s[p] == 'x');
                }
                if (is_maskable) {
                    if (idx >= lo && idx < hi) {
                        s[p] = '*';
                    }
                    ++idx;
                }
            }
            if (has_x && is_id) {
                ++i; /* X/x 属于号码一部分 */
            }
        }
        if (i == start) {
            ++i;
        }
    }
}

void
ai_mask_pii_text(const char* in, char* out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    if (!in) {
        out[0] = '\0';
        return;
    }
    size_t n = strlen(in);
    if (n + 1 > out_len) {
        n = out_len - 1;
    }
    memmove(out, in, n);
    out[n] = '\0';
    mask_emails(out, n);
    mask_digit_runs(out, n);
}

/* --------------------------------------------------------------------------
 * JSON 重建树
 * -------------------------------------------------------------------------- */

static void
attach_node(csilk_json_t* dst, const char* key, csilk_json_t* child, bool* changed)
{
    if (!dst || !child) {
        return;
    }
    if (csilk_json_is_object(child)) {
        csilk_json_add_object(dst, key, child);
    } else if (csilk_json_is_array(child)) {
        csilk_json_add_array(dst, key, child);
    } else if (csilk_json_is_string(child)) {
        if (!csilk_json_add_string(dst, key, csilk_json_string_value(child))) {
            csilk_json_free(child);
            return;
        }
        csilk_json_free(child);
    } else if (csilk_json_is_number(child)) {
        if (!csilk_json_add_number(dst, key, csilk_json_number_value(child))) {
            csilk_json_free(child);
            return;
        }
        csilk_json_free(child);
    } else if (csilk_json_is_bool(child)) {
        if (!csilk_json_add_bool(dst, key, csilk_json_bool_value(child))) {
            csilk_json_free(child);
            return;
        }
        csilk_json_free(child);
    } else { /* null */
        csilk_json_add_null(dst, key);
        csilk_json_free(child);
    }
}

/* 字符串节点：ADR-006 字符串金额在量化模式下量化；opaque 键保留原值；否则 PII 脱敏 */
static csilk_json_t*
mask_string_node(const csilk_json_t* v, const char* key, ai_privacy_mode_t mode, bool* changed)
{
    const char* s = csilk_json_string_value(v);
    if (mode == AI_PRIVACY_QUANTIZED && key && key_is_amount(key) && s && s[0]) {
        const char* p = s;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p != '\0') {
            char*  end = NULL;
            double val = strtod(p, &end);
            while (end && (*end == ' ' || *end == '\t')) {
                end++;
            }
            if (end && end != p && *end == '\0' && isfinite(val)) {
                double q = quantize_amount(val);
                char   qbuf[64];
                if (fabs(q - round(q)) < 1e-6 && fabs(q) < 1e15) {
                    snprintf(qbuf, sizeof(qbuf), "%.0f", q);
                } else {
                    snprintf(qbuf, sizeof(qbuf), "%.6g", q);
                }
                if (strcmp(s, qbuf) != 0) {
                    *changed = true;
                }
                return csilk_json_string_new(qbuf);
            }
        }
    }
    if (!key || !key_is_opaque(key)) {
        size_t len = s ? strlen(s) : 0;
        char*  buf = (char*)malloc(len + 1);
        if (!buf) {
            return NULL;
        }
        ai_mask_pii_text(s, buf, len + 1);
        if (s && strcmp(buf, s) != 0) {
            *changed = true;
        }
        csilk_json_t* out = csilk_json_string_new(buf);
        free(buf);
        return out;
    }
    /* opaque 键：在目标文档内新建字符串节点（值拷贝）。
     * 注意：绝不能用 csilk_json_copy(v) —— v 属于源文档 parsed，跨文档挂接会破坏
     * yyjson 内部结构导致 serialize 失败。mask_node 先于 free(parsed) 执行，s 仍有效。 */
    return csilk_json_string_new(s ? s : "");
}

/* 数值节点：金额模式且为金额键则量化 */
static csilk_json_t*
mask_number_node(const csilk_json_t* v, const char* key, bool amounts, bool* changed)
{
    double val = csilk_json_number_value(v);
    if (amounts && key && key_is_amount(key)) {
        double q = quantize_amount(val);
        if (q != val) {
            *changed = true;
        }
        return csilk_json_number(q);
    }
    return csilk_json_number(val);
}

static csilk_json_t*
mask_node(const csilk_json_t* v, const char* key, ai_privacy_mode_t mode, bool* changed)
{
    bool amounts = (mode == AI_PRIVACY_QUANTIZED);
    if (!v) {
        return csilk_json_null();
    }
    if (csilk_json_is_object(v)) {
        csilk_json_t* out = csilk_json_object();
        size_t        size = csilk_json_object_size(v);
        for (size_t i = 0; i < size; ++i) {
            const char*   k = csilk_json_object_key(v, i);
            csilk_json_t* child = csilk_json_object_val(v, i);
            if (!k) {
                continue;
            }
            if (key_is_dropped(k) ||
                (mode == AI_PRIVACY_RATIO_ONLY && key_is_ratio_only_dropped(k))) {
                *changed = true;
                continue;
            }
            /* k 是源文档 v 的借用指针（csilk add_* 不深拷键，序列化前依赖其存活）。
             * 直接借用、不 strdup/不 free；mask_json_or_text 保证在 free(parsed) 前
             * 完成 serialize，键名在此期间始终有效。 */
            csilk_json_t* masked_child = mask_node(child, k, mode, changed);
            if (!masked_child) {
                csilk_json_free(out);
                return NULL;
            }
            attach_node(out, k, masked_child, changed);
        }
        return out;
    }
    if (csilk_json_is_array(v)) {
        csilk_json_t* out = csilk_json_array();
        size_t        size = csilk_json_array_size(v);
        bool          inject_weight = false;
        double        pos_sum =
            (mode == AI_PRIVACY_RATIO_ONLY) ? scan_array_ratio_total(v, &inject_weight) : 0.0;
        for (size_t i = 0; i < size; ++i) {
            csilk_json_t* elem = csilk_json_array_get(v, i);
            csilk_json_t* masked_elem = mask_node(elem, key, mode, changed);
            if (!masked_elem) {
                csilk_json_free(out);
                return NULL;
            }
            if (inject_weight && csilk_json_is_object(elem) &&
                csilk_json_is_object(masked_elem) && !csilk_json_get(elem, "weight_pct") &&
                !csilk_json_get(elem, "share_pct")) {
                double val = 0.0;
                double wp = 0.0;
                if (extract_array_elem_primary_value(elem, &val) && val > 0.0 && pos_sum > 0.0) {
                    wp = round((val / pos_sum) * 10000.0) / 100.0;
                }
                csilk_json_add_number(masked_elem, "weight_pct", wp);
                *changed = true;
            }
            csilk_json_array_append(out, masked_elem);
        }
        return out;
    }
    if (csilk_json_is_string(v)) {
        return mask_string_node(v, key, mode, changed);
    }
    if (csilk_json_is_number(v)) {
        return mask_number_node(v, key, amounts, changed);
    }
    if (csilk_json_is_bool(v)) {
        return csilk_json_bool(csilk_json_bool_value(v));
    }
    /* null / 其他 */
    return csilk_json_null();
}

/* --------------------------------------------------------------------------
 * 对外接口
 * -------------------------------------------------------------------------- */

ai_privacy_mode_t
ai_privacy_mode_parse(const char* s)
{
    if (!s || !s[0]) {
        return AI_PRIVACY_FULL;
    }
    if (strcasecmp(s, "ratio_only") == 0 || strcasecmp(s, "ratio") == 0) {
        return AI_PRIVACY_RATIO_ONLY;
    }
    if (strcasecmp(s, "quantized") == 0 || strcmp(s, "1") == 0) {
        return AI_PRIVACY_QUANTIZED;
    }
    return AI_PRIVACY_FULL;
}

const char*
ai_privacy_mode_to_string(ai_privacy_mode_t mode)
{
    switch (mode) {
        case AI_PRIVACY_RATIO_ONLY:
            return "ratio_only";
        case AI_PRIVACY_QUANTIZED:
            return "quantized";
        default:
            return "full";
    }
}

ai_privacy_mode_t
ai_privacy_mode_from_env(void)
{
    const char* pmode = getenv("MINEFOLIO_AI_PRIVACY_MODE");
    if (pmode && pmode[0]) {
        return ai_privacy_mode_parse(pmode);
    }
    const char* v = getenv("MINEFOLIO_AI_MASK_AMOUNTS");
    if (v && strcmp(v, "1") == 0) {
        return AI_PRIVACY_QUANTIZED;
    }
    return AI_PRIVACY_FULL;
}

ai_privacy_mode_t
ai_privacy_mode_effective(ai_privacy_mode_t env_mode,
                          ai_privacy_mode_t cfg_mode,
                          ai_privacy_mode_t req_mode)
{
    ai_privacy_mode_t m = env_mode;
    if ((int)cfg_mode > (int)m) {
        m = cfg_mode;
    }
    if ((int)req_mode > (int)m) {
        m = req_mode;
    }
    return m;
}

static bool
is_skip_tool(const char* tool_name, ai_privacy_mode_t mode)
{
    if (!tool_name || tool_name[0] == '\0') {
        return false;
    }
    static const char* skip[] = {
        "get_current_time",
        "calculate_date_range",
        "get_exchange_rate",
        "web_search",
        "fetch_webpage",
        "list_skills",
        "use_skill",
    };
    for (size_t i = 0; i < sizeof(skip) / sizeof(skip[0]); ++i) {
        if (strcmp(tool_name, skip[i]) == 0) {
            return true;
        }
    }
    if (mode == AI_PRIVACY_RATIO_ONLY) {
        if (strcmp(tool_name, "calculate_compound_interest") == 0 ||
            strcmp(tool_name, "calculate_loan_repayment") == 0) {
            return true;
        }
    }
    return false;
}

bool
ai_mask_amounts_enabled(void)
{
    return ai_privacy_mode_from_env() >= AI_PRIVACY_QUANTIZED;
}

static char*
mask_json_or_text(const char* raw, ai_privacy_mode_t mode)
{
    if (!raw) {
        return NULL;
    }
    csilk_json_t* parsed = csilk_json_parse(raw);
    if (parsed) {
        bool          changed = false;
        csilk_json_t* masked = mask_node(parsed, NULL, mode, &changed);
        if (!masked) {
            csilk_json_free(parsed);
            return NULL;
        }
        /* 序列化必须在 free(parsed) 之前完成：out 的键借用 parsed 的内存，
         * 提前释放会让键名悬空、serialize 返回 NULL。 */
        size_t len = 0;
        char*  out = csilk_json_serialize(masked, &len);
        csilk_json_free(masked);
        csilk_json_free(parsed);
        if (!out) {
            return NULL;
        }
        /* 未产生任何变化 → 返回逐字节一致副本，避免下游 JSON 比较漂移 */
        if (!changed) {
            free(out);
            return strdup(raw);
        }
        return out;
    }
    /* 非 JSON（纯文本 / MCP 原始返回）→ 整体 PII 脱敏 */
    size_t len = strlen(raw);
    char*  out = (char*)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    ai_mask_pii_text(raw, out, len + 1);
    return out;
}

char*
ai_mask_tool_result_ex(const char* tool_name, const char* raw_json, ai_privacy_mode_t mode)
{
    if (!raw_json) {
        return NULL;
    }
    if (is_skip_tool(tool_name, mode)) {
        return strdup(raw_json);
    }
    return mask_json_or_text(raw_json, mode);
}

char*
ai_mask_tool_result(const char* tool_name, const char* raw_json)
{
    return ai_mask_tool_result_ex(tool_name, raw_json, ai_privacy_mode_from_env());
}

char*
ai_mask_workflow_context_ex(const char* workflow_id, const char* json, ai_privacy_mode_t mode)
{
    (void)workflow_id;
    if (!json) {
        return NULL;
    }
    return mask_json_or_text(json, mode);
}

char*
ai_mask_workflow_context(const char* workflow_id, const char* json)
{
    return ai_mask_workflow_context_ex(workflow_id, json, ai_privacy_mode_from_env());
}

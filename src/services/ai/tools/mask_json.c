#include "services/ai/tools/mask_priv.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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
 * Amount quantization: 1 significant digit (order of magnitude)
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
 * JSON reconstruction tree
 * -------------------------------------------------------------------------- */

static void
attach_node(csilk_json_t* dst, const char* key, csilk_json_t* child)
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

/* String nodes: ADR-006 string amounts quantized in quantization mode; opaque keys keep original value; otherwise PII redacted */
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
    /* Opaque keys: create a new string node in the target document (value copy).
     * Note: never use csilk_json_copy(v) - v belongs to the source document parsed, and cross-document
     * mounting corrupts yyjson internals causing serialize failure. mask_priv_mask_node runs before free(parsed), so s is still valid. */
    return csilk_json_string_new(s ? s : "");
}

/* Number nodes: quantized in amount mode when the key is an amount key */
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

csilk_json_t*
mask_priv_mask_node(const csilk_json_t* v, const char* key, ai_privacy_mode_t mode, bool* changed)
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
            /* k is a borrowed pointer to the source document's v (csilk add_* does not deep-copy keys and relies on their
             * liveness until serialization). Borrow directly without strdup/free; mask_json_or_text guarantees
             * serialization completes before free(parsed), so key names remain valid throughout. */
            csilk_json_t* masked_child = mask_priv_mask_node(child, k, mode, changed);
            if (!masked_child) {
                csilk_json_free(out);
                return NULL;
            }
            attach_node(out, k, masked_child);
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
            csilk_json_t* masked_elem = mask_priv_mask_node(elem, key, mode, changed);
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
    /* null / other */
    return csilk_json_null();
}

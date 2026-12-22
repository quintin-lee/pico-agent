#include "core/financial/rebalance.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static void
safe_copy_str(const char* src, char* dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dst_sz, "%s", src);
}

static bool
is_digits_only(const char* s, size_t expected_len)
{
    if (!s || strlen(s) != expected_len) {
        return false;
    }
    for (size_t i = 0; i < expected_len; i++) {
        if (!isdigit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

static bool
ends_with_ci(const char* s, const char* suffix)
{
    if (!s || !suffix) {
        return false;
    }
    size_t slen = strlen(s);
    size_t xlen = strlen(suffix);
    if (slen < xlen) {
        return false;
    }
    return strcasecmp(s + slen - xlen, suffix) == 0;
}

static bool
starts_with_ci_and_digit(const char* s, const char* prefix)
{
    if (!s || !prefix) {
        return false;
    }
    size_t plen = strlen(prefix);
    if (strncasecmp(s, prefix, plen) != 0) {
        return false;
    }
    return isdigit((unsigned char)s[plen]);
}

static bool
is_us_alpha_ticker(const char* s)
{
    if (!s) {
        return false;
    }
    size_t len = strlen(s);
    if (len < 1 || len > 5) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (!isalpha((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

bool
mf_rebalance_is_valid_dimension(const char* dimension)
{
    if (!dimension || !dimension[0]) {
        return false;
    }
    return strcmp(dimension, "asset_class") == 0 || strcmp(dimension, "currency") == 0 ||
           strcmp(dimension, "market") == 0;
}

void
mf_rebalance_classify_asset_class(const char* asset_type, char* out_key, size_t out_sz)
{
    if (!out_key || out_sz == 0) {
        return;
    }
    if (!asset_type || !asset_type[0]) {
        safe_copy_str("other", out_key, out_sz);
        return;
    }
    if (strcasecmp(asset_type, "stock") == 0 || strcasecmp(asset_type, "equity") == 0) {
        safe_copy_str("stock", out_key, out_sz);
    } else if (strcasecmp(asset_type, "fund") == 0 || strcasecmp(asset_type, "etf") == 0) {
        safe_copy_str("fund", out_key, out_sz);
    } else if (strcasecmp(asset_type, "bond") == 0) {
        safe_copy_str("bond", out_key, out_sz);
    } else if (strcasecmp(asset_type, "crypto") == 0) {
        safe_copy_str("crypto", out_key, out_sz);
    } else if (strcasecmp(asset_type, "gold") == 0 ||
               strcasecmp(asset_type, "commodity") == 0) {
        safe_copy_str("commodity", out_key, out_sz);
    } else if (strcasecmp(asset_type, "cash") == 0 || strcasecmp(asset_type, "bank") == 0 ||
               strcasecmp(asset_type, "deposit") == 0 ||
               strcasecmp(asset_type, "money_market") == 0) {
        safe_copy_str("cash", out_key, out_sz);
    } else if (strcasecmp(asset_type, "real_estate") == 0 ||
               strcasecmp(asset_type, "property") == 0) {
        safe_copy_str("real_estate", out_key, out_sz);
    } else {
        safe_copy_str("other", out_key, out_sz);
    }
}

void
mf_rebalance_classify_market(const char* symbol,
                             const char* asset_type,
                             const char* currency,
                             char*       out_key,
                             size_t      out_sz)
{
    if (!out_key || out_sz == 0) {
        return;
    }
    const char* sym   = (symbol && symbol[0]) ? symbol : "";
    const char* atype = (asset_type && asset_type[0]) ? asset_type : "";
    const char* cur   = (currency && currency[0]) ? currency : "CNY";

    if (strcasecmp(atype, "crypto") == 0 || strcasecmp(cur, "BTC") == 0 ||
        strcasecmp(cur, "ETH") == 0 || strcasecmp(cur, "USDT") == 0 ||
        strcasecmp(cur, "USDC") == 0 || strncasecmp(sym, "BTC", 3) == 0 ||
        strncasecmp(sym, "ETH", 3) == 0) {
        safe_copy_str("crypto", out_key, out_sz);
        return;
    }

    if (strcasecmp(atype, "gold") == 0 || strcasecmp(atype, "commodity") == 0 ||
        strncasecmp(sym, "AU", 2) == 0 || strncasecmp(sym, "XAU", 3) == 0 ||
        strncasecmp(sym, "AG", 2) == 0) {
        safe_copy_str("commodity", out_key, out_sz);
        return;
    }

    if (sym[0]) {
        if (starts_with_ci_and_digit(sym, "sh") || starts_with_ci_and_digit(sym, "sz") ||
            starts_with_ci_and_digit(sym, "bj") || ends_with_ci(sym, ".SS") ||
            ends_with_ci(sym, ".SZ") || ends_with_ci(sym, ".BJ") || is_digits_only(sym, 6)) {
            safe_copy_str("cn", out_key, out_sz);
            return;
        }
        if (strncasecmp(sym, "hk", 2) == 0 || ends_with_ci(sym, ".HK") ||
            is_digits_only(sym, 5)) {
            safe_copy_str("hk", out_key, out_sz);
            return;
        }
        if (strncasecmp(sym, "us", 2) == 0 || ends_with_ci(sym, ".US") ||
            (strcasecmp(cur, "USD") == 0 && is_us_alpha_ticker(sym))) {
            safe_copy_str("us", out_key, out_sz);
            return;
        }
    }

    if (strcasecmp(cur, "CNY") == 0 || strcasecmp(cur, "RMB") == 0) {
        safe_copy_str("cn", out_key, out_sz);
    } else if (strcasecmp(cur, "HKD") == 0) {
        safe_copy_str("hk", out_key, out_sz);
    } else if (strcasecmp(cur, "USD") == 0) {
        safe_copy_str("us", out_key, out_sz);
    } else {
        safe_copy_str("global", out_key, out_sz);
    }
}

const char*
mf_rebalance_bucket_label(const char* dimension, const char* bucket_key)
{
    if (!bucket_key || !bucket_key[0]) {
        return "";
    }
    if (dimension && strcmp(dimension, "asset_class") == 0) {
        static const struct {
            const char* key;
            const char* label;
        } k_ac[] = {
            {"stock", "股票"},
            {"fund", "基金 / ETF"},
            {"bond", "债券"},
            {"cash", "现金与固收"},
            {"commodity", "黄金 / 大宗商品"},
            {"crypto", "加密货币"},
            {"real_estate", "不动产"},
            {"other", "其他资产"},
        };
        for (size_t i = 0; i < sizeof(k_ac) / sizeof(k_ac[0]); i++) {
            if (strcmp(k_ac[i].key, bucket_key) == 0) {
                return k_ac[i].label;
            }
        }
    } else if (dimension && strcmp(dimension, "market") == 0) {
        static const struct {
            const char* key;
            const char* label;
        } k_mkt[] = {
            {"cn", "A股 / 人民币"},
            {"hk", "港股 / 港元"},
            {"us", "美股 / 美元"},
            {"crypto", "加密市场"},
            {"commodity", "黄金 / 大宗"},
            {"global", "海外其他"},
        };
        for (size_t i = 0; i < sizeof(k_mkt) / sizeof(k_mkt[0]); i++) {
            if (strcmp(k_mkt[i].key, bucket_key) == 0) {
                return k_mkt[i].label;
            }
        }
    }
    return bucket_key;
}

int
mf_rebalance_compute(const char*                        dimension,
                     const mf_rebalance_bucket_input_t* inputs,
                     size_t                             n_inputs,
                     double                             additional_cash,
                     double                             drift_threshold_pct,
                     mf_rebalance_bucket_result_t*      out_results,
                     mf_rebalance_summary_t*            out_summary)
{
    if (!out_summary) {
        return -1;
    }
    memset(out_summary, 0, sizeof(*out_summary));

    double clean_cash      = (isfinite(additional_cash) && additional_cash > 0.0) ? additional_cash : 0.0;
    double clean_threshold = (isfinite(drift_threshold_pct) && drift_threshold_pct >= 0.0)
                                 ? drift_threshold_pct
                                 : 5.0;
    out_summary->additional_cash     = clean_cash;
    out_summary->drift_threshold_pct = clean_threshold;

    if (!inputs || n_inputs == 0) {
        out_summary->projected_total_value = clean_cash;
        return 0;
    }

    double total_val      = 0.0;
    double target_sum_pct = 0.0;
    for (size_t i = 0; i < n_inputs; i++) {
        double cv = (isfinite(inputs[i].current_value) && inputs[i].current_value > 0.0)
                        ? inputs[i].current_value
                        : 0.0;
        double tw = (isfinite(inputs[i].target_weight_pct) && inputs[i].target_weight_pct > 0.0)
                        ? inputs[i].target_weight_pct
                        : 0.0;
        total_val += cv;
        target_sum_pct += tw;
    }

    double projected_total = total_val + clean_cash;
    if (projected_total < 0.0) {
        projected_total = 0.0;
    }
    bool has_targets = (target_sum_pct > 0.01);

    out_summary->total_value           = total_val;
    out_summary->projected_total_value = projected_total;
    out_summary->target_weight_sum_pct = target_sum_pct;
    out_summary->has_targets           = has_targets;

    for (size_t i = 0; i < n_inputs; i++) {
        double cv = (isfinite(inputs[i].current_value) && inputs[i].current_value > 0.0)
                        ? inputs[i].current_value
                        : 0.0;
        double tw = (isfinite(inputs[i].target_weight_pct) && inputs[i].target_weight_pct > 0.0)
                        ? inputs[i].target_weight_pct
                        : 0.0;
        double cw = (total_val > 1e-8) ? (cv / total_val) * 100.0 : 0.0;

        double drift  = 0.0;
        double tv     = 0.0;
        double delta  = 0.0;
        bool   rebal  = false;
        const char* act = "hold";

        if (has_targets) {
            drift = cw - tw;
            tv    = projected_total * (tw / 100.0);
            delta = tv - cv;
            double abs_d = fabs(drift);
            if (abs_d > out_summary->max_abs_drift_pct) {
                out_summary->max_abs_drift_pct = abs_d;
            }
            if ((abs_d >= clean_threshold - 1e-9 && fabs(delta) >= 0.01) ||
                (clean_cash > 0.01 && delta >= 0.01)) {
                rebal = true;
                if (delta > 0.0) {
                    act = "buy";
                    out_summary->total_buy_amount += delta;
                } else {
                    act = "sell";
                    out_summary->total_sell_amount += (-delta);
                }
                out_summary->needs_rebalance_count++;
            }
        }

        if (out_results) {
            safe_copy_str(
                inputs[i].bucket_key, out_results[i].bucket_key, sizeof(out_results[i].bucket_key));
            safe_copy_str(mf_rebalance_bucket_label(dimension, inputs[i].bucket_key),
                          out_results[i].label,
                          sizeof(out_results[i].label));
            out_results[i].current_value      = cv;
            out_results[i].current_weight_pct = cw;
            out_results[i].target_weight_pct  = tw;
            out_results[i].drift_pct          = drift;
            out_results[i].target_value       = tv;
            out_results[i].delta_amount       = delta;
            safe_copy_str(act, out_results[i].action, sizeof(out_results[i].action));
            out_results[i].needs_rebalance = rebal;
            out_results[i].asset_count     = inputs[i].asset_count;
        }
    }

    out_summary->turnover_amount =
        0.5 * (out_summary->total_buy_amount + out_summary->total_sell_amount);
    return 0;
}

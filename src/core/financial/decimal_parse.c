#include "core/financial/decimal.h"
#include "core/financial/decimal_internal.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

decimal_err_t
decimal_from_string(const char* str, decimal_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (!str || !*str) {
        *out = decimal_zero();
        return DECIMAL_OK;
    }

    /* Skip leading whitespace */
    while (isspace((unsigned char)*str)) {
        str++;
    }

    if (!*str) {
        *out = decimal_zero();
        return DECIMAL_OK;
    }

    int sign = 1;
    if (*str == '-') {
        sign = -1;
        str++;
    } else if (*str == '+') {
        str++;
    }

    dec_u128_t integer_part = dec_u128_zero();
    uint64_t   frac_part = 0;
    int32_t    scale = 0;
    int32_t    exp_offset = 0;
    bool       has_dot = false;
    bool       has_digits = false;
    bool       last_was_comma = false;
    dec_u128_t ten = dec_u128_from_u64(10ULL);

    while (*str) {
        unsigned char ch = (unsigned char)*str;
        if (ch >= '0' && ch <= '9') {
            has_digits = true;
            last_was_comma = false;
            if (!has_dot) {
                u256_t p = u128_mul_u128(integer_part, ten);
                p = u256_add(p, u256_from_u128(dec_u128_from_u64((uint64_t)(ch - '0'))));
                if (!dec_u128_is_zero(p.hi)) {
                    *out = decimal_zero();
                    return DECIMAL_ERR_OVERFLOW;
                }
                integer_part = p.lo;
            } else {
                if (scale < DECIMAL_MAX_SCALE) {
                    frac_part = frac_part * 10ULL + (uint64_t)(ch - '0');
                    scale++;
                }
            }
        } else if (ch == '.') {
            if (has_dot || last_was_comma) {
                *out = decimal_zero();
                return DECIMAL_ERR_PARSE;
            }
            has_dot = true;
        } else if (ch == ',') {
            /* Thousands separator allowed only between integer digits */
            if (!has_digits || has_dot || last_was_comma) {
                *out = decimal_zero();
                return DECIMAL_ERR_PARSE;
            }
            last_was_comma = true;
        } else if (ch == 'e' || ch == 'E') {
            if (!has_digits || last_was_comma) {
                *out = decimal_zero();
                return DECIMAL_ERR_PARSE;
            }
            str++;
            int exp_sign = 1;
            if (*str == '-') {
                exp_sign = -1;
                str++;
            } else if (*str == '+') {
                str++;
            }
            if (*str < '0' || *str > '9') {
                *out = decimal_zero();
                return DECIMAL_ERR_PARSE;
            }
            int32_t exp_val = 0;
            while (*str >= '0' && *str <= '9') {
                if (exp_val < 100000) {
                    exp_val = exp_val * 10 + (*str - '0');
                }
                str++;
            }
            exp_offset = exp_sign * exp_val;
            break;
        } else if (isspace(ch)) {
            break;
        } else {
            *out = decimal_zero();
            return DECIMAL_ERR_PARSE;
        }
        str++;
    }

    /* Trailing whitespace only; reject middle whitespace or trailing non-whitespace characters */
    while (isspace((unsigned char)*str)) {
        str++;
    }

    if (*str != '\0' || !has_digits || last_was_comma) {
        *out = decimal_zero();
        return DECIMAL_ERR_PARSE;
    }

    u256_t scaled = u128_mul_u128(integer_part, pow10_u128(scale));
    scaled = u256_add(scaled, u256_from_u128(dec_u128_from_u64(frac_part)));
    if (!dec_u128_is_zero(scaled.hi)) {
        *out = decimal_zero();
        return DECIMAL_ERR_OVERFLOW;
    }

    int32_t eff_scale = scale - exp_offset;
    if (dec_u128_is_zero(scaled.lo)) {
        out->mantissa = dec_i128_zero();
        if (eff_scale < 0) {
            out->scale = 0;
        } else if (eff_scale > DECIMAL_MAX_SCALE) {
            out->scale = DECIMAL_MAX_SCALE;
        } else {
            out->scale = eff_scale;
        }
        return DECIMAL_OK;
    }

    if (eff_scale < 0) {
        int32_t shift = -eff_scale;
        if (shift > 38) {
            *out = decimal_zero();
            return DECIMAL_ERR_OVERFLOW;
        }
        u256_t p = u128_mul_u128(scaled.lo, pow10_u128(shift));
        if (!dec_u128_is_zero(p.hi)) {
            *out = decimal_zero();
            return DECIMAL_ERR_OVERFLOW;
        }
        scaled.lo = p.lo;
        eff_scale = 0;
    } else if (eff_scale > DECIMAL_MAX_SCALE) {
        int32_t drop = eff_scale - DECIMAL_MAX_SCALE;
        if (drop > 38) {
            scaled.lo = dec_u128_zero();
        } else {
            dec_u128_t div = pow10_u128(drop);
            dec_u128_t q, rem;
            dec_u128_div_rem(scaled.lo, div, &q, &rem);
            if (dec_u128_cmp(rem, dec_u128_shr(div, 1)) >= 0) {
                q = dec_u128_add(q, dec_u128_from_u64(1ULL));
            }
            scaled.lo = q;
        }
        eff_scale = DECIMAL_MAX_SCALE;
    }

    if (sign < 0) {
        if (dec_u128_cmp(scaled.lo, dec_u128_min_neg_mag()) > 0) {
            *out = decimal_zero();
            return DECIMAL_ERR_OVERFLOW;
        }
        out->mantissa = decimal_negate_magnitude(scaled.lo);
    } else {
        if (dec_u128_cmp(scaled.lo, dec_u128_max_pos_i128()) > 0) {
            *out = decimal_zero();
            return DECIMAL_ERR_OVERFLOW;
        }
        out->mantissa = dec_i128_from_u128(scaled.lo);
    }

    out->scale = eff_scale;
    return DECIMAL_OK;
}

/**
 * @brief 由 double 构造定点数（系统对外的浮点转换边界）
 */
decimal_err_t
decimal_from_double(double d, int32_t scale, decimal_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (isnan(d) || isinf(d)) {
        *out = decimal_zero();
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (scale < 0) {
        scale = 0;
    }
    if (scale > DECIMAL_MAX_SCALE) {
        scale = DECIMAL_MAX_SCALE;
    }

    char buf[64];
    int  n = snprintf(buf, sizeof(buf), "%.*f", (int)scale, d);
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        *out = decimal_zero();
        return DECIMAL_ERR_OVERFLOW;
    }
    return decimal_from_string(buf, out);
}

/**
 * @brief 定点数转 double（仅供展示/DTO 边界使用）
 */
double
decimal_to_double(decimal_t d)
{
    return dec_i128_to_double(d.mantissa) / dec_u128_to_double(pow10_u128(d.scale));
}

/**
 * @brief 按内部原始 scale 将定点数格式化为十进制字符串
 */
int
decimal_to_string(decimal_t d, char* buf, size_t buf_size)
{
    return decimal_to_string_fixed(d, d.scale, buf, buf_size);
}

/**
 * @brief 按指定 scale 将定点数格式化为十进制字符串
 */
int
decimal_to_string_fixed(decimal_t d, int32_t target_scale, char* buf, size_t buf_size)
{
    if (!buf || buf_size == 0) {
        return 0;
    }

    if (target_scale < 0) {
        target_scale = 0;
    }
    if (target_scale > DECIMAL_MAX_SCALE) {
        target_scale = DECIMAL_MAX_SCALE;
    }

    if (d.scale < 0 || d.scale > DECIMAL_MAX_SCALE) {
        return snprintf(buf, buf_size, "0");
    }

    decimal_t rounded = d;
    if (d.scale > target_scale) {
        if (decimal_round(d, target_scale, ROUND_HALF_UP, &rounded) != DECIMAL_OK ||
            rounded.scale < 0 || rounded.scale > DECIMAL_MAX_SCALE) {
            return snprintf(buf, buf_size, "0");
        }
    }

    bool       is_neg = dec_i128_is_neg(rounded.mantissa);
    dec_u128_t u = dec_i128_abs_u128(rounded.mantissa);

    dec_u128_t p = pow10_u128(rounded.scale);
    dec_u128_t int_part = u;
    dec_u128_t frac_u = dec_u128_zero();
    if (!dec_u128_is_zero(p)) {
        dec_u128_div_rem(u, p, &int_part, &frac_u);
    }

    if (dec_u128_is_zero(u)) {
        is_neg = false;
    }

    char int_str[64];
    char frac_str[64];

    /* Format int part */
    if (dec_u128_is_zero(int_part)) {
        strcpy(int_str, "0");
    } else {
        dec_u128_t ten = dec_u128_from_u64(10ULL);
        int        idx = 0;
        while (!dec_u128_is_zero(int_part)) {
            dec_u128_t q, r;
            dec_u128_div_rem(int_part, ten, &q, &r);
            int_str[idx++] = (char)('0' + (int)dec_u128_lo64(r));
            int_part = q;
        }
        int_str[idx] = '\0';
        /* Reverse */
        for (int i = 0, j = idx - 1; i < j; i++, j--) {
            char tmp = int_str[i];
            int_str[i] = int_str[j];
            int_str[j] = tmp;
        }
    }

    /* Format frac part */
    if (target_scale > 0) {
        uint64_t frac_part = dec_u128_lo64(frac_u);
        int      idx = rounded.scale;
        frac_str[idx] = '\0';
        while (idx > 0) {
            frac_str[--idx] = (char)('0' + (int)(frac_part % 10ULL));
            frac_part /= 10ULL;
        }
        int current_len = rounded.scale;
        while (current_len < target_scale && current_len < (int)sizeof(frac_str) - 1) {
            frac_str[current_len++] = '0';
        }
        frac_str[current_len] = '\0';
        return snprintf(buf, buf_size, "%s%s.%s", is_neg ? "-" : "", int_str, frac_str);
    }

    return snprintf(buf, buf_size, "%s%s", is_neg ? "-" : "", int_str);
}

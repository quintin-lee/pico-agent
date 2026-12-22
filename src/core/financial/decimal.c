#include "core/financial/decimal.h"
#include "core/financial/decimal_internal.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * @file decimal.c
 * @brief 128 位定点高精度十进制运算引擎实现
 *
 * 核心表示：真实数值 = mantissa * 10^(-scale)（mantissa 为 128 位带符号整数，
 * 由 decimal_int128_native.h 或 decimal_int128_portable.h 提供底层实现）。
 * 例如 19.99 → mantissa=1999, scale=2。引擎保证：
 * - 加减：对齐到较大 scale 后做溢出检测的整数运算；
 * - 乘除：用自实现的 256 位无符号中间量完成精确乘除，最后一次性舍入；
 * - 舍入：支持 HALF_UP/HALF_EVEN/DOWN/UP/CEIL/FLOOR 六种模式；
 * - 边界：所有可能溢出的路径都返回 DECIMAL_ERR_OVERFLOW，绝不让 UB 发生。
 * 本文件是金融计算精度的基础——禁止在业务层用 double 替代这里的运算。
 */

static decimal_err_t
decimal_pack_magnitude(dec_u128_t mag, bool is_neg, int32_t scale, decimal_t* out)
{
    if (is_neg) {
        if (dec_u128_cmp(mag, dec_u128_min_neg_mag()) > 0) {
            return DECIMAL_ERR_OVERFLOW;
        }
        out->mantissa = decimal_negate_magnitude(mag);
    } else {
        if (dec_u128_cmp(mag, dec_u128_max_pos_i128()) > 0) {
            return DECIMAL_ERR_OVERFLOW;
        }
        out->mantissa = dec_i128_from_u128(mag);
    }
    out->scale = scale;
    return DECIMAL_OK;
}

/**
 * @brief 构造零值（mantissa=0, scale=0）
 */
decimal_t
decimal_zero(void)
{
    decimal_t d;
    d.mantissa = dec_i128_zero();
    d.scale = 0;
    return d;
}

/**
 * @brief 构造单位值 1（mantissa=1, scale=0）
 */
decimal_t
decimal_one(void)
{
    decimal_t d;
    d.mantissa = dec_i128_from_i64(1);
    d.scale = 0;
    return d;
}

/**
 * @brief 由 64 位整数构造定点数（scale 固定为 0）
 */
decimal_t
decimal_from_int(int64_t val)
{
    decimal_t d;
    d.mantissa = dec_i128_from_i64(val);
    d.scale = 0;
    return d;
}

/**
 * @brief 返回尾数低 64 位（供微基准防优化 sink 或诊断使用）
 */
uint64_t
decimal_mantissa_low64(decimal_t d)
{
    return dec_i128_lo64(d.mantissa);
}

/**
 * @brief 由整数部分与小数部分分别构造定点数
 *
 * 计算规则：mantissa = integer_part * 10^scale ± fractional_part。
 * scale 会被钳制到 [0, DECIMAL_MAX_SCALE]。
 */
decimal_t
decimal_from_parts(int64_t integer_part, int64_t fractional_part, int32_t scale)
{
    if (scale < 0) {
        scale = 0;
    }
    if (scale > DECIMAL_MAX_SCALE) {
        scale = DECIMAL_MAX_SCALE;
    }

    dec_i128_t m = dec_i128_zero();
    (void)dec_i128_mul_overflow(dec_i128_from_i64(integer_part), pow10_val(scale), &m);
    if (integer_part >= 0) {
        (void)dec_i128_add_overflow(m, dec_i128_from_i64(fractional_part), &m);
    } else {
        (void)dec_i128_sub_overflow(m, dec_i128_from_i64(fractional_part), &m);
    }

    decimal_t d;
    d.mantissa = m;
    d.scale = scale;
    return d;
}

/**
 * @brief 定点数加法：先对齐 scale，再做带溢出检测的整数加法
 */
decimal_err_t
decimal_add(decimal_t a, decimal_t b, decimal_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (a.scale < 0 || a.scale > DECIMAL_MAX_SCALE || b.scale < 0 || b.scale > DECIMAL_MAX_SCALE) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    int32_t    max_scale = a.scale > b.scale ? a.scale : b.scale;
    dec_i128_t m_a = a.mantissa;
    dec_i128_t m_b = b.mantissa;

    if (a.scale < max_scale) {
        int32_t diff = max_scale - a.scale;
        if (dec_i128_mul_overflow(m_a, pow10_val(diff), &m_a)) {
            return DECIMAL_ERR_OVERFLOW;
        }
    }
    if (b.scale < max_scale) {
        int32_t diff = max_scale - b.scale;
        if (dec_i128_mul_overflow(m_b, pow10_val(diff), &m_b)) {
            return DECIMAL_ERR_OVERFLOW;
        }
    }

    if (dec_i128_add_overflow(m_a, m_b, &out->mantissa)) {
        return DECIMAL_ERR_OVERFLOW;
    }
    out->scale = max_scale;
    return DECIMAL_OK;
}

/**
 * @brief 定点数减法：先对齐 scale，再做带溢出检测的整数减法
 */
decimal_err_t
decimal_sub(decimal_t a, decimal_t b, decimal_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (a.scale < 0 || a.scale > DECIMAL_MAX_SCALE || b.scale < 0 || b.scale > DECIMAL_MAX_SCALE) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    int32_t    max_scale = a.scale > b.scale ? a.scale : b.scale;
    dec_i128_t m_a = a.mantissa;
    dec_i128_t m_b = b.mantissa;

    if (a.scale < max_scale) {
        int32_t diff = max_scale - a.scale;
        if (dec_i128_mul_overflow(m_a, pow10_val(diff), &m_a)) {
            return DECIMAL_ERR_OVERFLOW;
        }
    }
    if (b.scale < max_scale) {
        int32_t diff = max_scale - b.scale;
        if (dec_i128_mul_overflow(m_b, pow10_val(diff), &m_b)) {
            return DECIMAL_ERR_OVERFLOW;
        }
    }

    if (dec_i128_sub_overflow(m_a, m_b, &out->mantissa)) {
        return DECIMAL_ERR_OVERFLOW;
    }
    out->scale = max_scale;
    return DECIMAL_OK;
}

/**
 * @brief 定点数乘法：用 256 位中间量精确相乘，必要时一次性舍入
 */
decimal_err_t
decimal_mul(decimal_t a, decimal_t b, decimal_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (a.scale < 0 || a.scale > DECIMAL_MAX_SCALE || b.scale < 0 || b.scale > DECIMAL_MAX_SCALE) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    int32_t scale = a.scale + b.scale;
    if (dec_i128_is_zero(a.mantissa) || dec_i128_is_zero(b.mantissa)) {
        if (scale > DECIMAL_MAX_SCALE) {
            scale = DECIMAL_MAX_SCALE;
        }
        out->mantissa = dec_i128_zero();
        out->scale = scale;
        return DECIMAL_OK;
    }

    bool a_neg = dec_i128_is_neg(a.mantissa);
    bool b_neg = dec_i128_is_neg(b.mantissa);
    bool is_neg = (a_neg != b_neg);

    dec_u128_t u_a = dec_i128_abs_u128(a.mantissa);
    dec_u128_t u_b = dec_i128_abs_u128(b.mantissa);
    u256_t     prod = u128_mul_u128(u_a, u_b);

    if (scale > DECIMAL_MAX_SCALE) {
        int32_t diff = scale - DECIMAL_MAX_SCALE;
        u256_t  D = u256_from_u128(pow10_u128(diff));
        u256_t  Q, Rem;
        u256_div_rem(prod, D, &Q, &Rem);

        int cmp_half = u256_cmp(u256_add(Rem, Rem), D);
        if (cmp_half >= 0) {
            Q = u256_add(Q, u256_from_u128(dec_u128_from_u64(1ULL)));
        }

        if (!dec_u128_is_zero(Q.hi)) {
            return DECIMAL_ERR_OVERFLOW;
        }
        return decimal_pack_magnitude(Q.lo, is_neg, DECIMAL_MAX_SCALE, out);
    }

    if (!dec_u128_is_zero(prod.hi)) {
        return DECIMAL_ERR_OVERFLOW;
    }
    return decimal_pack_magnitude(prod.lo, is_neg, scale, out);
}

/**
 * @brief 定点数除法：用 256 位中间量精确相除，按指定模式舍入到目标 scale
 */
decimal_err_t
decimal_div(decimal_t a, decimal_t b, int32_t target_scale, round_mode_t mode, decimal_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (dec_i128_is_zero(b.mantissa)) {
        *out = decimal_zero();
        return DECIMAL_ERR_DIV_BY_ZERO;
    }
    if (target_scale < 0 || target_scale > DECIMAL_MAX_SCALE) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (mode < ROUND_HALF_UP || mode > ROUND_FLOOR) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (a.scale < 0 || a.scale > DECIMAL_MAX_SCALE || b.scale < 0 || b.scale > DECIMAL_MAX_SCALE) {
        return DECIMAL_ERR_INVALID_ARG;
    }

    if (dec_i128_is_zero(a.mantissa)) {
        out->mantissa = dec_i128_zero();
        out->scale = target_scale;
        return DECIMAL_OK;
    }

    bool a_neg = dec_i128_is_neg(a.mantissa);
    bool b_neg = dec_i128_is_neg(b.mantissa);
    bool is_neg = (a_neg != b_neg);

    dec_u128_t u_a = dec_i128_abs_u128(a.mantissa);
    dec_u128_t u_b = dec_i128_abs_u128(b.mantissa);

    int32_t shift = target_scale + b.scale - a.scale;
    u256_t  N, D;
    if (shift >= 0) {
        N = u128_mul_u128(u_a, pow10_u128(shift));
        D = u256_from_u128(u_b);
    } else {
        N = u256_from_u128(u_a);
        D = u128_mul_u128(u_b, pow10_u128(-shift));
    }

    u256_t Q, Rem;
    u256_div_rem(N, D, &Q, &Rem);

    bool has_rem = !u256_is_zero(Rem);
    int  cmp_half = u256_cmp(u256_add(Rem, Rem), D);

    bool round_up = false;
    switch (mode) {
    case ROUND_HALF_UP:
        if (cmp_half >= 0) {
            round_up = true;
        }
        break;
    case ROUND_HALF_EVEN:
        if (cmp_half > 0) {
            round_up = true;
        } else if (cmp_half == 0) {
            if (dec_u128_is_odd(Q.lo)) {
                round_up = true;
            }
        }
        break;
    case ROUND_DOWN:
        round_up = false;
        break;
    case ROUND_UP:
        if (has_rem) {
            round_up = true;
        }
        break;
    case ROUND_CEIL:
        if (!is_neg && has_rem) {
            round_up = true;
        }
        break;
    case ROUND_FLOOR:
        if (is_neg && has_rem) {
            round_up = true;
        }
        break;
    }

    if (round_up) {
        Q = u256_add(Q, u256_from_u128(dec_u128_from_u64(1ULL)));
    }

    if (!dec_u128_is_zero(Q.hi)) {
        return DECIMAL_ERR_OVERFLOW;
    }
    return decimal_pack_magnitude(Q.lo, is_neg, target_scale, out);
}

/**
 * @brief 返回定点数的绝对值（INT128_MIN 原样返回）
 */
decimal_t
decimal_abs(decimal_t d)
{
    if (dec_i128_is_neg(d.mantissa)) {
        d.mantissa = dec_i128_neg(d.mantissa);
    }
    return d;
}

/**
 * @brief 返回定点数的相反数（INT128_MIN 原样返回）
 */
decimal_t
decimal_neg(decimal_t d)
{
    d.mantissa = dec_i128_neg(d.mantissa);
    return d;
}

/**
 * @brief 比较两个定点数的大小
 */
int
decimal_cmp(decimal_t a, decimal_t b)
{
    bool a_zero = dec_i128_is_zero(a.mantissa);
    bool b_zero = dec_i128_is_zero(b.mantissa);
    if (a_zero && b_zero) {
        return 0;
    }
    bool a_neg = dec_i128_is_neg(a.mantissa);
    bool b_neg = dec_i128_is_neg(b.mantissa);

    if (a_zero) {
        return b_neg ? 1 : -1;
    }
    if (b_zero) {
        return a_neg ? -1 : 1;
    }
    if (a_neg != b_neg) {
        return a_neg ? -1 : 1;
    }

    dec_u128_t u_a = dec_i128_abs_u128(a.mantissa);
    dec_u128_t u_b = dec_i128_abs_u128(b.mantissa);

    int32_t max_scale = a.scale > b.scale ? a.scale : b.scale;
    u256_t  a_val = u128_mul_u128(u_a, pow10_u128(max_scale - a.scale));
    u256_t  b_val = u128_mul_u128(u_b, pow10_u128(max_scale - b.scale));

    int cmp = u256_cmp(a_val, b_val);
    return a_neg ? -cmp : cmp;
}

bool
decimal_is_zero(decimal_t d)
{
    return dec_i128_is_zero(d.mantissa);
}

bool
decimal_is_negative(decimal_t d)
{
    return dec_i128_is_neg(d.mantissa);
}

bool
decimal_is_positive(decimal_t d)
{
    return dec_i128_is_pos(d.mantissa);
}

/**
 * @brief 按指定模式与小数位数对定点数舍入
 */
decimal_err_t
decimal_round(decimal_t d, int32_t target_scale, round_mode_t mode, decimal_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (target_scale < 0 || target_scale > DECIMAL_MAX_SCALE) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (mode < ROUND_HALF_UP || mode > ROUND_FLOOR) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (d.scale < 0 || d.scale > DECIMAL_MAX_SCALE) {
        return DECIMAL_ERR_INVALID_ARG;
    }

    if (dec_i128_is_zero(d.mantissa)) {
        out->mantissa = dec_i128_zero();
        out->scale = target_scale;
        return DECIMAL_OK;
    }

    if (d.scale <= target_scale) {
        int32_t diff = target_scale - d.scale;
        if (diff == 0) {
            *out = d;
            return DECIMAL_OK;
        }
        dec_i128_t m;
        if (dec_i128_mul_overflow(d.mantissa, pow10_val(diff), &m)) {
            return DECIMAL_ERR_OVERFLOW;
        }
        out->mantissa = m;
        out->scale = target_scale;
        return DECIMAL_OK;
    }

    int32_t    diff = d.scale - target_scale;
    dec_u128_t p = pow10_u128(diff);

    bool       is_neg = dec_i128_is_neg(d.mantissa);
    dec_u128_t u = dec_i128_abs_u128(d.mantissa);

    dec_u128_t q, rem;
    dec_u128_div_rem(u, p, &q, &rem);
    bool has_rem = !dec_u128_is_zero(rem);
    int  cmp_half = dec_u128_cmp(rem, dec_u128_sub(p, rem));

    bool round_up = false;
    switch (mode) {
    case ROUND_HALF_UP:
        if (cmp_half >= 0) {
            round_up = true;
        }
        break;
    case ROUND_HALF_EVEN:
        if (cmp_half > 0) {
            round_up = true;
        } else if (cmp_half == 0) {
            if (dec_u128_is_odd(q)) {
                round_up = true;
            }
        }
        break;
    case ROUND_DOWN:
        round_up = false;
        break;
    case ROUND_UP:
        if (has_rem) {
            round_up = true;
        }
        break;
    case ROUND_CEIL:
        if (!is_neg && has_rem) {
            round_up = true;
        }
        break;
    case ROUND_FLOOR:
        if (is_neg && has_rem) {
            round_up = true;
        }
        break;
    }

    if (round_up) {
        q = dec_u128_add(q, dec_u128_from_u64(1ULL));
    }

    return decimal_pack_magnitude(q, is_neg, target_scale, out);
}

decimal_t
decimal_rescale(decimal_t d, int32_t target_scale)
{
    decimal_t out;
    if (decimal_round(d, target_scale, ROUND_HALF_UP, &out) == DECIMAL_OK) {
        return out;
    }
    return d;
}

decimal_t
decimal_min(decimal_t a, decimal_t b)
{
    return decimal_cmp(a, b) <= 0 ? a : b;
}

decimal_t
decimal_max(decimal_t a, decimal_t b)
{
    return decimal_cmp(a, b) >= 0 ? a : b;
}

#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "core/financial/decimal.h"

#if MINEFOLIO_DECIMAL_USE_INT128
#include "core/financial/decimal_int128_native.h"
#else
#include "core/financial/decimal_int128_portable.h"
#endif

/* 预计算的 10^0 ~ 10^38 幂表（10^38 仍在 128 位无符号整数范围内）。
 * 10^19 及以后无法用 ULL 字面量直接表示，故拆为高 64 位与低 64 位的形式书写。 */

static const dec_u128_t k_pow10[39] = {
    DEC_U128_C(0ULL, 1ULL),                                    /* 10^0 */
    DEC_U128_C(0ULL, 10ULL),                                   /* 10^1 */
    DEC_U128_C(0ULL, 100ULL),                                  /* 10^2 */
    DEC_U128_C(0ULL, 1000ULL),                                 /* 10^3 */
    DEC_U128_C(0ULL, 10000ULL),                                /* 10^4 */
    DEC_U128_C(0ULL, 100000ULL),                               /* 10^5 */
    DEC_U128_C(0ULL, 1000000ULL),                              /* 10^6 */
    DEC_U128_C(0ULL, 10000000ULL),                             /* 10^7 */
    DEC_U128_C(0ULL, 100000000ULL),                            /* 10^8 */
    DEC_U128_C(0ULL, 1000000000ULL),                           /* 10^9 */
    DEC_U128_C(0ULL, 10000000000ULL),                          /* 10^10 */
    DEC_U128_C(0ULL, 100000000000ULL),                         /* 10^11 */
    DEC_U128_C(0ULL, 1000000000000ULL),                        /* 10^12 */
    DEC_U128_C(0ULL, 10000000000000ULL),                       /* 10^13 */
    DEC_U128_C(0ULL, 100000000000000ULL),                      /* 10^14 */
    DEC_U128_C(0ULL, 1000000000000000ULL),                     /* 10^15 */
    DEC_U128_C(0ULL, 10000000000000000ULL),                    /* 10^16 */
    DEC_U128_C(0ULL, 100000000000000000ULL),                   /* 10^17 */
    DEC_U128_C(0ULL, 1000000000000000000ULL),                  /* 10^18 */
    DEC_U128_C(0ULL, 10000000000000000000ULL),                 /* 10^19 */
    DEC_U128_C(5ULL, 7766279631452241920ULL),                  /* 10^20 */
    DEC_U128_C(54ULL, 3875820019684212736ULL),                 /* 10^21 */
    DEC_U128_C(542ULL, 1864712049423024128ULL),                /* 10^22 */
    DEC_U128_C(5421ULL, 200376420520689664ULL),                /* 10^23 */
    DEC_U128_C(54210ULL, 2003764205206896640ULL),              /* 10^24 */
    DEC_U128_C(542101ULL, 1590897978359414784ULL),             /* 10^25 */
    DEC_U128_C(5421010ULL, 15908979783594147840ULL),           /* 10^26 */
    DEC_U128_C(54210108ULL, 11515845246265065472ULL),          /* 10^27 */
    DEC_U128_C(542101086ULL, 4477988020393345024ULL),          /* 10^28 */
    DEC_U128_C(5421010862ULL, 7886392056514347008ULL),         /* 10^29 */
    DEC_U128_C(54210108624ULL, 5076944270305263616ULL),        /* 10^30 */
    DEC_U128_C(542101086242ULL, 13875954555633532928ULL),      /* 10^31 */
    DEC_U128_C(5421010862427ULL, 9632337040368467968ULL),      /* 10^32 */
    DEC_U128_C(54210108624275ULL, 4089650035136921600ULL),     /* 10^33 */
    DEC_U128_C(542101086242752ULL, 4003012203950112768ULL),    /* 10^34 */
    DEC_U128_C(5421010862427522ULL, 3136633892082024448ULL),   /* 10^35 */
    DEC_U128_C(54210108624275221ULL, 12919594847110692864ULL), /* 10^36 */
    DEC_U128_C(542101086242752217ULL, 68739955140067328ULL),   /* 10^37 */
    DEC_U128_C(5421010862427522170ULL, 687399551400673280ULL)  /* 10^38 */
};

/**
 * @brief 查表返回 10^scale 的无符号值
 *
 * scale <= 0 时按 10^0 = 1 处理；超出表范围（> 38）时返回 0 作为哨兵值，
 * 调用方需自行判断。该表覆盖 DECIMAL_MAX_SCALE(18) 及乘除中间对齐所需的最大位数。
 *
 * @param scale 指数（0-38）
 * @return 10^scale 的 128 位无符号值；越界返回 0
 */
static inline dec_u128_t
pow10_u128(int32_t scale)
{
    if (scale <= 0) {
        return dec_u128_from_u64(1ULL);
    }
    if (scale <= 38) {
        return k_pow10[scale];
    }
    return dec_u128_zero();
}

/**
 * @brief 查表返回 10^scale 的有符号值（pow10_u128 的有符号版本）
 *
 * @param scale 指数（0-38）
 * @return 10^scale 的 128 位有符号值；越界返回 0
 */
static inline dec_i128_t
pow10_val(int32_t scale)
{
    if (scale <= 0) {
        return dec_i128_from_i64(1);
    }
    if (scale <= 38) {
        return dec_i128_from_u128(k_pow10[scale]);
    }
    return dec_i128_zero();
}

/**
 * @brief 把无符号幅值（调用方已保证 <= 2^127）转为对应的负数表示
 *
 * 在无符号域做 0 - mag 再按补码位模式转回有符号类型，可安全表达 INT128_MIN。
 *
 * @param mag 无符号幅值（<= 2^127）
 * @return 对应的负 128 位有符号整数
 */
static inline dec_i128_t
decimal_negate_magnitude(dec_u128_t mag)
{
    return dec_i128_negate_mag(mag);
}

/* =========================================================================
 * 256 位无符号整数运算（仅用于乘除/比较的中间精确计算）
 *
 * 之所以需要 256 位：两个 128 位 mantissa 相乘结果可达 256 位；
 * 除法时中间被除数还需再乘 10^shift。用 256 位中间量可以先保留完整精度，
 * 最后一步再舍入回 128 位，避免中间舍入误差。
 * 结构上以 hi/lo 两个 128 位半字拼成一个 256 位大端数值。
 * ========================================================================= */
typedef struct {
    dec_u128_t hi; /**< 高 128 位 */
    dec_u128_t lo; /**< 低 128 位 */
} u256_t;

static inline u256_t
u256_zero(void)
{
    u256_t r;
    r.hi = dec_u128_zero();
    r.lo = dec_u128_zero();
    return r;
}

static inline bool
u256_is_zero(u256_t a)
{
    return dec_u128_is_zero(a.hi) && dec_u128_is_zero(a.lo);
}

static inline u256_t
u256_from_u128(dec_u128_t v)
{
    u256_t r;
    r.hi = dec_u128_zero();
    r.lo = v;
    return r;
}

static inline int
u256_cmp(u256_t a, u256_t b)
{
    int cmp_hi = dec_u128_cmp(a.hi, b.hi);
    if (cmp_hi != 0) {
        return cmp_hi;
    }
    return dec_u128_cmp(a.lo, b.lo);
}

static inline u256_t
u256_add(u256_t a, u256_t b)
{
    u256_t   r;
    uint64_t carry = 0;
    r.lo = dec_u128_add_carry(a.lo, b.lo, &carry);
    r.hi = dec_u128_add(dec_u128_add(a.hi, b.hi), dec_u128_from_u64(carry));
    return r;
}

static inline u256_t
u256_sub(u256_t a, u256_t b)
{
    u256_t r;
    r.lo = dec_u128_sub(a.lo, b.lo);
    dec_u128_t borrow = (dec_u128_cmp(a.lo, b.lo) < 0) ? dec_u128_from_u64(1ULL) : dec_u128_zero();
    r.hi = dec_u128_sub(dec_u128_sub(a.hi, b.hi), borrow);
    return r;
}

static inline u256_t
u256_shr1(u256_t a)
{
    u256_t r;
    r.lo = dec_u128_or(dec_u128_shr(a.lo, 1), dec_u128_shl(a.hi, 127));
    r.hi = dec_u128_shr(a.hi, 1);
    return r;
}

static inline u256_t
u256_shl(u256_t a, int shift)
{
    if (shift <= 0) {
        return a;
    }
    if (shift >= 256) {
        return u256_zero();
    }
    if (shift >= 128) {
        u256_t r;
        r.hi = dec_u128_shl(a.lo, shift - 128);
        r.lo = dec_u128_zero();
        return r;
    }
    u256_t r;
    r.hi = dec_u128_or(dec_u128_shl(a.hi, shift), dec_u128_shr(a.lo, 128 - shift));
    r.lo = dec_u128_shl(a.lo, shift);
    return r;
}

static inline int
u256_clz(u256_t a)
{
    if (!dec_u128_is_zero(a.hi)) {
        return dec_u128_clz(a.hi);
    }
    if (!dec_u128_is_zero(a.lo)) {
        return 128 + dec_u128_clz(a.lo);
    }
    return 256;
}

/**
 * @brief 两个 128 位数相乘得到精确的 256 位乘积
 */
static inline u256_t
u128_mul_u128(dec_u128_t a, dec_u128_t b)
{
    uint64_t a_lo = dec_u128_lo64(a);
    uint64_t a_hi = dec_u128_hi64(a);
    uint64_t b_lo = dec_u128_lo64(b);
    uint64_t b_hi = dec_u128_hi64(b);

    dec_u128_t p0 = dec_u64_mul_u64(a_lo, b_lo);
    dec_u128_t p1 = dec_u64_mul_u64(a_lo, b_hi);
    dec_u128_t p2 = dec_u64_mul_u64(a_hi, b_lo);
    dec_u128_t p3 = dec_u64_mul_u64(a_hi, b_hi);

    uint64_t   c1 = 0;
    uint64_t   c2 = 0;
    dec_u128_t mid = dec_u128_add_carry(p1, dec_u128_from_u64(dec_u128_hi64(p0)), &c1);
    dec_u128_t mid2 = dec_u128_add_carry(mid, p2, &c2);

    dec_u128_t carry_hi = dec_u128_make(c1 + c2, 0ULL);

    u256_t r;
    r.lo = dec_u128_make(dec_u128_lo64(mid2), dec_u128_lo64(p0));
    r.hi = dec_u128_add(dec_u128_add(p3, dec_u128_from_u64(dec_u128_hi64(mid2))), carry_hi);
    return r;
}

/**
 * @brief 256 位无符号除法：num / den，同时输出商和余数
 */
static inline void
u256_div_rem(u256_t num, u256_t den, u256_t* q_out, u256_t* rem_out)
{
    if (u256_is_zero(den)) {
        if (q_out) {
            *q_out = u256_zero();
        }
        if (rem_out) {
            *rem_out = u256_zero();
        }
        return;
    }

    int cmp = u256_cmp(num, den);
    if (cmp < 0) {
        if (q_out) {
            *q_out = u256_zero();
        }
        if (rem_out) {
            *rem_out = num;
        }
        return;
    }
    if (cmp == 0) {
        if (q_out) {
            *q_out = u256_from_u128(dec_u128_from_u64(1ULL));
        }
        if (rem_out) {
            *rem_out = u256_zero();
        }
        return;
    }

    int    shift = u256_clz(den) - u256_clz(num);
    u256_t current_den = u256_shl(den, shift);
    u256_t q = u256_zero();

    for (int i = shift; i >= 0; i--) {
        if (u256_cmp(num, current_den) >= 0) {
            num = u256_sub(num, current_den);
            if (i >= 128) {
                q.hi = dec_u128_set_bit(q.hi, i - 128);
            } else {
                q.lo = dec_u128_set_bit(q.lo, i);
            }
        }
        current_den = u256_shr1(current_den);
    }

    if (q_out) {
        *q_out = q;
    }
    if (rem_out) {
        *rem_out = num;
    }
}

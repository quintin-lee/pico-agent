#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "core/financial/decimal.h"

/**
 * @file decimal_int128_portable.h
 * @brief 128 位整数原语的纯标准 C（2x64 位）便携实现
 *
 * 不依赖 __int128 或任何编译器内建扩展，兼容 MSVC 与 32 位目标（ARMv7/i686/wasm32）。
 * 仅在 MINEFOLIO_DECIMAL_USE_INT128 == 0 时由 decimal_internal.h 包含。
 */

typedef decimal_i128_t dec_i128_t;

typedef struct {
    uint64_t lo; /**< 低 64 位 */
    uint64_t hi; /**< 高 64 位 */
} dec_u128_t;

#define DEC_U128_C(hi64, lo64) {(uint64_t)(lo64), (uint64_t)(hi64)}

static inline int64_t
dec_u64_to_i64_bits(uint64_t u)
{
    int64_t s;
    memcpy(&s, &u, sizeof(s));
    return s;
}

static inline uint64_t
dec_i64_to_u64_bits(int64_t s)
{
    uint64_t u;
    memcpy(&u, &s, sizeof(u));
    return u;
}

static inline dec_u128_t
dec_i128_to_u128_bits(dec_i128_t v)
{
    dec_u128_t r;
    r.lo = v.lo;
    r.hi = dec_i64_to_u64_bits(v.hi);
    return r;
}

static inline int
dec_clz64_portable(uint64_t x)
{
    if (x == 0) {
        return 64;
    }
    int n = 0;
    if ((x & 0xFFFFFFFF00000000ULL) == 0) {
        n += 32;
        x <<= 32;
    }
    if ((x & 0xFFFF000000000000ULL) == 0) {
        n += 16;
        x <<= 16;
    }
    if ((x & 0xFF00000000000000ULL) == 0) {
        n += 8;
        x <<= 8;
    }
    if ((x & 0xF000000000000000ULL) == 0) {
        n += 4;
        x <<= 4;
    }
    if ((x & 0xC000000000000000ULL) == 0) {
        n += 2;
        x <<= 2;
    }
    if ((x & 0x8000000000000000ULL) == 0) {
        n += 1;
    }
    return n;
}

/* 构造与访问 */
static inline dec_u128_t
dec_u128_zero(void)
{
    dec_u128_t r = {0ULL, 0ULL};
    return r;
}

static inline dec_u128_t
dec_u128_from_u64(uint64_t v)
{
    dec_u128_t r = {v, 0ULL};
    return r;
}

static inline dec_u128_t
dec_u128_make(uint64_t hi, uint64_t lo)
{
    dec_u128_t r = {lo, hi};
    return r;
}

static inline uint64_t
dec_u128_lo64(dec_u128_t v)
{
    return v.lo;
}

static inline uint64_t
dec_u128_hi64(dec_u128_t v)
{
    return v.hi;
}

static inline dec_u128_t
dec_u128_max_pos_i128(void)
{
    dec_u128_t r = {0xFFFFFFFFFFFFFFFFULL, 0x7FFFFFFFFFFFFFFFULL};
    return r;
}

static inline dec_u128_t
dec_u128_min_neg_mag(void)
{
    dec_u128_t r = {0ULL, 0x8000000000000000ULL};
    return r;
}

static inline dec_i128_t
dec_i128_zero(void)
{
    dec_i128_t r = {0ULL, 0};
    return r;
}

static inline dec_i128_t
dec_i128_from_i64(int64_t v)
{
    dec_i128_t r;
    r.lo = dec_i64_to_u64_bits(v);
    r.hi = (v < 0) ? -1 : 0;
    return r;
}

static inline uint64_t
dec_i128_lo64(dec_i128_t v)
{
    return v.lo;
}

static inline dec_i128_t
dec_i128_from_u128(dec_u128_t v)
{
    dec_i128_t r;
    r.lo = v.lo;
    r.hi = dec_u64_to_i64_bits(v.hi);
    return r;
}

/* 谓词与比较 */
static inline bool
dec_u128_is_zero(dec_u128_t v)
{
    return v.hi == 0ULL && v.lo == 0ULL;
}

static inline bool
dec_u128_is_odd(dec_u128_t v)
{
    return (v.lo & 1ULL) != 0ULL;
}

static inline int
dec_u128_cmp(dec_u128_t a, dec_u128_t b)
{
    if (a.hi < b.hi) {
        return -1;
    }
    if (a.hi > b.hi) {
        return 1;
    }
    if (a.lo < b.lo) {
        return -1;
    }
    if (a.lo > b.lo) {
        return 1;
    }
    return 0;
}

static inline bool
dec_i128_is_zero(dec_i128_t v)
{
    return v.hi == 0 && v.lo == 0ULL;
}

static inline bool
dec_i128_is_neg(dec_i128_t v)
{
    return v.hi < 0;
}

static inline bool
dec_i128_is_pos(dec_i128_t v)
{
    return v.hi > 0 || (v.hi == 0 && v.lo != 0ULL);
}

static inline bool
dec_i128_is_min(dec_i128_t v)
{
    return v.lo == 0ULL && dec_i64_to_u64_bits(v.hi) == 0x8000000000000000ULL;
}

/* 符号与幅值 */
static inline dec_u128_t
dec_i128_abs_u128(dec_i128_t v)
{
    dec_u128_t u = dec_i128_to_u128_bits(v);
    if (v.hi >= 0) {
        return u;
    }
    dec_u128_t r;
    r.lo = 0ULL - u.lo;
    r.hi = 0ULL - u.hi - (u.lo != 0ULL ? 1ULL : 0ULL);
    return r;
}

static inline dec_i128_t
dec_i128_negate_mag(dec_u128_t mag)
{
    dec_u128_t r;
    r.lo = 0ULL - mag.lo;
    r.hi = 0ULL - mag.hi - (mag.lo != 0ULL ? 1ULL : 0ULL);
    return dec_i128_from_u128(r);
}

static inline dec_i128_t
dec_i128_neg(dec_i128_t v)
{
    if (dec_i128_is_min(v)) {
        return v;
    }
    return dec_i128_negate_mag(dec_i128_to_u128_bits(v));
}

/* 无符号算术与位运算 */
static inline dec_u128_t
dec_u128_add(dec_u128_t a, dec_u128_t b)
{
    dec_u128_t r;
    r.lo = a.lo + b.lo;
    r.hi = a.hi + b.hi + (r.lo < a.lo ? 1ULL : 0ULL);
    return r;
}

static inline dec_u128_t
dec_u128_add_carry(dec_u128_t a, dec_u128_t b, uint64_t* carry_out)
{
    dec_u128_t r;
    r.lo = a.lo + b.lo;
    uint64_t c0 = (r.lo < a.lo) ? 1ULL : 0ULL;
    uint64_t h1 = a.hi + b.hi;
    uint64_t c1 = (h1 < a.hi) ? 1ULL : 0ULL;
    r.hi = h1 + c0;
    uint64_t c2 = (r.hi < h1) ? 1ULL : 0ULL;
    *carry_out = c1 + c2;
    return r;
}

static inline dec_u128_t
dec_u128_sub(dec_u128_t a, dec_u128_t b)
{
    dec_u128_t r;
    r.lo = a.lo - b.lo;
    r.hi = a.hi - b.hi - (a.lo < b.lo ? 1ULL : 0ULL);
    return r;
}

static inline dec_u128_t
dec_u128_shl(dec_u128_t a, int shift)
{
    if (shift <= 0) {
        return a;
    }
    if (shift >= 128) {
        return dec_u128_zero();
    }
    if (shift == 64) {
        return dec_u128_make(a.lo, 0ULL);
    }
    if (shift > 64) {
        return dec_u128_make(a.lo << (shift - 64), 0ULL);
    }
    return dec_u128_make((a.hi << shift) | (a.lo >> (64 - shift)), a.lo << shift);
}

static inline dec_u128_t
dec_u128_shr(dec_u128_t a, int shift)
{
    if (shift <= 0) {
        return a;
    }
    if (shift >= 128) {
        return dec_u128_zero();
    }
    if (shift == 64) {
        return dec_u128_make(0ULL, a.hi);
    }
    if (shift > 64) {
        return dec_u128_make(0ULL, a.hi >> (shift - 64));
    }
    return dec_u128_make(a.hi >> shift, (a.lo >> shift) | (a.hi << (64 - shift)));
}

static inline dec_u128_t
dec_u128_or(dec_u128_t a, dec_u128_t b)
{
    return dec_u128_make(a.hi | b.hi, a.lo | b.lo);
}

static inline dec_u128_t
dec_u128_set_bit(dec_u128_t v, int bit)
{
    if (bit < 0 || bit >= 128) {
        return v;
    }
    if (bit >= 64) {
        v.hi |= (1ULL << (bit - 64));
    } else {
        v.lo |= (1ULL << bit);
    }
    return v;
}

static inline int
dec_u128_clz(dec_u128_t a)
{
    if (a.hi != 0ULL) {
        return dec_clz64_portable(a.hi);
    }
    if (a.lo != 0ULL) {
        return 64 + dec_clz64_portable(a.lo);
    }
    return 128;
}

static inline dec_u128_t
dec_u64_mul_u64(uint64_t a, uint64_t b)
{
    uint64_t a_lo = a & 0xFFFFFFFFULL;
    uint64_t a_hi = a >> 32;
    uint64_t b_lo = b & 0xFFFFFFFFULL;
    uint64_t b_hi = b >> 32;

    uint64_t p0 = a_lo * b_lo;
    uint64_t p1 = a_lo * b_hi;
    uint64_t p2 = a_hi * b_lo;
    uint64_t p3 = a_hi * b_hi;

    uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
    uint64_t lo = (p0 & 0xFFFFFFFFULL) | (mid << 32);
    uint64_t hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
    return dec_u128_make(hi, lo);
}

static inline void
dec_u128_div_rem(dec_u128_t num, dec_u128_t den, dec_u128_t* q_out, dec_u128_t* rem_out)
{
    if (dec_u128_is_zero(den)) {
        if (q_out) {
            *q_out = dec_u128_zero();
        }
        if (rem_out) {
            *rem_out = dec_u128_zero();
        }
        return;
    }

    if (num.hi == 0ULL && den.hi == 0ULL) {
        if (q_out) {
            *q_out = dec_u128_from_u64(num.lo / den.lo);
        }
        if (rem_out) {
            *rem_out = dec_u128_from_u64(num.lo % den.lo);
        }
        return;
    }

    int cmp = dec_u128_cmp(num, den);
    if (cmp < 0) {
        if (q_out) {
            *q_out = dec_u128_zero();
        }
        if (rem_out) {
            *rem_out = num;
        }
        return;
    }
    if (cmp == 0) {
        if (q_out) {
            *q_out = dec_u128_from_u64(1ULL);
        }
        if (rem_out) {
            *rem_out = dec_u128_zero();
        }
        return;
    }

    int        shift = dec_u128_clz(den) - dec_u128_clz(num);
    dec_u128_t current_den = dec_u128_shl(den, shift);
    dec_u128_t q = dec_u128_zero();

    for (int i = shift; i >= 0; i--) {
        if (dec_u128_cmp(num, current_den) >= 0) {
            num = dec_u128_sub(num, current_den);
            q = dec_u128_set_bit(q, i);
        }
        current_den = dec_u128_shr(current_den, 1);
    }

    if (q_out) {
        *q_out = q;
    }
    if (rem_out) {
        *rem_out = num;
    }
}

/* 带溢出检测的有符号算术 */
static inline bool
dec_i128_add_overflow(dec_i128_t a, dec_i128_t b, dec_i128_t* out)
{
    bool       a_neg = (a.hi < 0);
    bool       b_neg = (b.hi < 0);
    dec_u128_t sum = dec_u128_add(dec_i128_to_u128_bits(a), dec_i128_to_u128_bits(b));
    dec_i128_t s = dec_i128_from_u128(sum);
    *out = s;
    return (a_neg == b_neg) && (a_neg != (s.hi < 0));
}

static inline bool
dec_i128_sub_overflow(dec_i128_t a, dec_i128_t b, dec_i128_t* out)
{
    bool       a_neg = (a.hi < 0);
    bool       b_neg = (b.hi < 0);
    dec_u128_t diff = dec_u128_sub(dec_i128_to_u128_bits(a), dec_i128_to_u128_bits(b));
    dec_i128_t d = dec_i128_from_u128(diff);
    *out = d;
    return (a_neg != b_neg) && (a_neg != (d.hi < 0));
}

static inline bool
dec_i128_mul_overflow(dec_i128_t a, dec_i128_t b, dec_i128_t* out)
{
    if (dec_i128_is_zero(a) || dec_i128_is_zero(b)) {
        *out = dec_i128_zero();
        return false;
    }

    bool       a_neg = dec_i128_is_neg(a);
    bool       b_neg = dec_i128_is_neg(b);
    bool       is_neg = (a_neg != b_neg);
    dec_u128_t ua = dec_i128_abs_u128(a);
    dec_u128_t ub = dec_i128_abs_u128(b);

    if (ua.hi != 0ULL && ub.hi != 0ULL) {
        return true;
    }

    dec_u128_t p0 = dec_u64_mul_u64(ua.lo, ub.lo);
    dec_u128_t p1 = (ua.hi != 0ULL) ? dec_u64_mul_u64(ua.hi, ub.lo) : dec_u64_mul_u64(ua.lo, ub.hi);
    if (p1.hi != 0ULL) {
        return true;
    }

    uint64_t hi = p0.hi + p1.lo;
    if (hi < p0.hi) {
        return true;
    }

    dec_u128_t mag = dec_u128_make(hi, p0.lo);
    if (is_neg) {
        if (dec_u128_cmp(mag, dec_u128_min_neg_mag()) > 0) {
            return true;
        }
        *out = dec_i128_negate_mag(mag);
    } else {
        if (dec_u128_cmp(mag, dec_u128_max_pos_i128()) > 0) {
            return true;
        }
        *out = dec_i128_from_u128(mag);
    }
    return false;
}

/* 浮点转换（仅 DTO 边界使用） */
static inline double
dec_u128_to_double(dec_u128_t v)
{
    return (double)v.hi * 18446744073709551616.0 + (double)v.lo;
}

static inline double
dec_i128_to_double(dec_i128_t v)
{
    double mag = dec_u128_to_double(dec_i128_abs_u128(v));
    return dec_i128_is_neg(v) ? -mag : mag;
}

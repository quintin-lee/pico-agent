#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "core/financial/decimal.h"

/**
 * @file decimal_int128_native.h
 * @brief 128 位整数原语的原生 __int128 实现（GCC/Clang 64 位目标）
 *
 * 仅在 MINEFOLIO_DECIMAL_USE_INT128 == 1 时由 decimal_internal.h 包含。
 */

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif

typedef __int128_t        dec_i128_t;
typedef unsigned __int128 dec_u128_t;

#define DEC_U128_C(hi64, lo64)                                                                     \
    ((((unsigned __int128)(uint64_t)(hi64)) << 64) | (unsigned __int128)(uint64_t)(lo64))

/* 构造与访问 */
static inline dec_u128_t
dec_u128_zero(void)
{
    return (dec_u128_t)0;
}

static inline dec_u128_t
dec_u128_from_u64(uint64_t v)
{
    return (dec_u128_t)v;
}

static inline dec_u128_t
dec_u128_make(uint64_t hi, uint64_t lo)
{
    return (((dec_u128_t)hi) << 64) | (dec_u128_t)lo;
}

static inline uint64_t
dec_u128_lo64(dec_u128_t v)
{
    return (uint64_t)v;
}

static inline uint64_t
dec_u128_hi64(dec_u128_t v)
{
    return (uint64_t)(v >> 64);
}

static inline dec_u128_t
dec_u128_max_pos_i128(void)
{
    return ((dec_u128_t)1 << 127) - (dec_u128_t)1;
}

static inline dec_u128_t
dec_u128_min_neg_mag(void)
{
    return (dec_u128_t)1 << 127;
}

static inline dec_i128_t
dec_i128_zero(void)
{
    return (dec_i128_t)0;
}

static inline dec_i128_t
dec_i128_from_i64(int64_t v)
{
    return (dec_i128_t)v;
}

static inline uint64_t
dec_i128_lo64(dec_i128_t v)
{
    return (uint64_t)v;
}

static inline dec_i128_t
dec_i128_from_u128(dec_u128_t v)
{
    return (dec_i128_t)v;
}

/* 谓词与比较 */
static inline bool
dec_u128_is_zero(dec_u128_t v)
{
    return v == 0;
}

static inline bool
dec_u128_is_odd(dec_u128_t v)
{
    return (v & 1) != 0;
}

static inline int
dec_u128_cmp(dec_u128_t a, dec_u128_t b)
{
    if (a < b) {
        return -1;
    }
    if (a > b) {
        return 1;
    }
    return 0;
}

static inline bool
dec_i128_is_zero(dec_i128_t v)
{
    return v == 0;
}

static inline bool
dec_i128_is_neg(dec_i128_t v)
{
    return v < 0;
}

static inline bool
dec_i128_is_pos(dec_i128_t v)
{
    return v > 0;
}

static inline bool
dec_i128_is_min(dec_i128_t v)
{
    return v == (dec_i128_t)dec_u128_min_neg_mag();
}

/* 符号与幅值 */
static inline dec_u128_t
dec_i128_abs_u128(dec_i128_t v)
{
    return (v < 0) ? (dec_u128_t)(-(dec_u128_t)v) : (dec_u128_t)v;
}

static inline dec_i128_t
dec_i128_negate_mag(dec_u128_t mag)
{
    return (dec_i128_t)((dec_u128_t)0 - mag);
}

static inline dec_i128_t
dec_i128_neg(dec_i128_t v)
{
    if (dec_i128_is_min(v)) {
        return v;
    }
    return -v;
}

/* 无符号算术与位运算 */
static inline dec_u128_t
dec_u128_add(dec_u128_t a, dec_u128_t b)
{
    return a + b;
}

static inline dec_u128_t
dec_u128_add_carry(dec_u128_t a, dec_u128_t b, uint64_t* carry_out)
{
    dec_u128_t r = a + b;
    *carry_out = (r < a) ? 1ULL : 0ULL;
    return r;
}

static inline dec_u128_t
dec_u128_sub(dec_u128_t a, dec_u128_t b)
{
    return a - b;
}

static inline dec_u128_t
dec_u128_shl(dec_u128_t a, int shift)
{
    if (shift <= 0) {
        return a;
    }
    if (shift >= 128) {
        return 0;
    }
    return a << shift;
}

static inline dec_u128_t
dec_u128_shr(dec_u128_t a, int shift)
{
    if (shift <= 0) {
        return a;
    }
    if (shift >= 128) {
        return 0;
    }
    return a >> shift;
}

static inline dec_u128_t
dec_u128_or(dec_u128_t a, dec_u128_t b)
{
    return a | b;
}

static inline dec_u128_t
dec_u128_set_bit(dec_u128_t v, int bit)
{
    if (bit < 0 || bit >= 128) {
        return v;
    }
    return v | ((dec_u128_t)1 << bit);
}

static inline int
dec_u128_clz(dec_u128_t a)
{
    uint64_t hi = (uint64_t)(a >> 64);
    if (hi != 0) {
        return __builtin_clzll(hi);
    }
    uint64_t lo = (uint64_t)a;
    if (lo != 0) {
        return 64 + __builtin_clzll(lo);
    }
    return 128;
}

static inline dec_u128_t
dec_u64_mul_u64(uint64_t a, uint64_t b)
{
    return (dec_u128_t)a * (dec_u128_t)b;
}

static inline void
dec_u128_div_rem(dec_u128_t num, dec_u128_t den, dec_u128_t* q_out, dec_u128_t* rem_out)
{
    if (den == 0) {
        if (q_out) {
            *q_out = 0;
        }
        if (rem_out) {
            *rem_out = 0;
        }
        return;
    }
    if (q_out) {
        *q_out = num / den;
    }
    if (rem_out) {
        *rem_out = num % den;
    }
}

/* 带溢出检测的有符号算术 */
static inline bool
dec_i128_add_overflow(dec_i128_t a, dec_i128_t b, dec_i128_t* out)
{
    return __builtin_add_overflow(a, b, out);
}

static inline bool
dec_i128_sub_overflow(dec_i128_t a, dec_i128_t b, dec_i128_t* out)
{
    return __builtin_sub_overflow(a, b, out);
}

static inline bool
dec_i128_mul_overflow(dec_i128_t a, dec_i128_t b, dec_i128_t* out)
{
    return __builtin_mul_overflow(a, b, out);
}

/* 浮点转换（仅 DTO 边界使用） */
static inline double
dec_u128_to_double(dec_u128_t v)
{
    return (double)v;
}

static inline double
dec_i128_to_double(dec_i128_t v)
{
    return (double)v;
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

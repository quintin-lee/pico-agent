#include "core/financial/rate.h"

/**
 * @file rate.c
 * @brief 汇率乘数类型（rate_t）的实现与金额换算
 *
 * rate_t 表达「1 单位 from_currency = factor 单位 to_currency」的乘数关系。
 * 例如 USD→CNY 的 factor=7.25 表示 1 美元兑换 7.25 元人民币。
 * 设计要点：
 * - 只支持「乘法换算」，不做双向隐式推导；反向汇率为显式调用 rate_invert()；
 * - 链式换算要求中间币种严格匹配（a.to == b.from）；
 * - 所有换算按目标币种精度舍入，避免浮点误差进入账本。
 */

/**
 * @brief 构造单位汇率（factor = 1，即同币种兑换）
 *
 * 常用作零值/错误路径的占位返回值，以及 scale 非法时的回退值。
 *
 * @param from_cur 源币种
 * @param to_cur   目标币种
 * @return factor 为 1 的汇率对象
 */
rate_t
rate_one(currency_t from_cur, currency_t to_cur)
{
    rate_t r = {.factor = decimal_one(), .from_currency = from_cur, .to_currency = to_cur};
    return r;
}

/**
 * @brief 由定点数直接构造汇率（不校验正负）
 *
 * @param factor   兑换乘数
 * @param from_cur 源币种
 * @param to_cur   目标币种
 * @return 组合后的 rate_t
 */
rate_t
rate_from_decimal(decimal_t factor, currency_t from_cur, currency_t to_cur)
{
    rate_t r = {.factor = factor, .from_currency = from_cur, .to_currency = to_cur};
    return r;
}

/**
 * @brief 从字符串解析汇率
 *
 * @param str      汇率字符串，如 "7.25"
 * @param from_cur 源币种
 * @param to_cur   目标币种
 * @param out      输出 rate_t，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         其余为 decimal_from_string() 的错误码
 */
decimal_err_t
rate_from_string(const char* str, currency_t from_cur, currency_t to_cur, rate_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    decimal_t     d;
    decimal_err_t err = decimal_from_string(str, &d);
    if (err != DECIMAL_OK) {
        return err;
    }
    out->factor = d;
    out->from_currency = from_cur;
    out->to_currency = to_cur;
    return DECIMAL_OK;
}

/**
 * @brief 由 double 构造汇率
 *
 * @param d        浮点汇率
 * @param scale    小数位数（0-18）
 * @param from_cur 源币种
 * @param to_cur   目标币种
 * @param out      输出 rate_t，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         其余为 decimal_from_double() 的错误码
 */
decimal_err_t
rate_from_double(double d, int32_t scale, currency_t from_cur, currency_t to_cur, rate_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    decimal_t     dec;
    decimal_err_t err = decimal_from_double(d, scale, &dec);
    if (err != DECIMAL_OK) {
        return err;
    }
    out->factor = dec;
    out->from_currency = from_cur;
    out->to_currency = to_cur;
    return DECIMAL_OK;
}

/**
 * @brief 汇率乘数转 double（仅用于展示/DTO 边界）
 *
 * @param r 汇率
 * @return 浮点数近似值
 */
double
rate_to_double(rate_t r)
{
    return decimal_to_double(r.factor);
}

/**
 * @brief 按内部原始 scale 将汇率格式化为字符串
 *
 * @param r        汇率
 * @param buf      输出缓冲区
 * @param buf_size 缓冲区容量
 * @return 写入字符数；缓冲区不足时按 snprintf 语义返回「完整字符串所需长度」（可能 >= buf_size），调用方需据此扩容
 */
int
rate_to_string(rate_t r, char* buf, size_t buf_size)
{
    return decimal_to_string(r.factor, buf, buf_size);
}

/**
 * @brief 按指定 scale 将汇率格式化为定点字符串
 *
 * @param r        汇率
 * @param scale    目标小数位数
 * @param buf      输出缓冲区
 * @param buf_size 缓冲区容量
 * @return 写入字符数；缓冲区不足时按 snprintf 语义返回「完整字符串所需长度」（可能 >= buf_size），调用方需据此扩容
 */
int
rate_to_string_fixed(rate_t r, int32_t scale, char* buf, size_t buf_size)
{
    return decimal_to_string_fixed(r.factor, scale, buf, buf_size);
}

/**
 * @brief 使用汇率把金额从源币种换算到目标币种
 *
 * 计算公式：out.amount = round(in.amount * r.factor, 目标币种精度)
 *
 * 前置校验：输入金额的币种必须与 r.from_currency 一致，否则拒绝换算
 * （不做隐式链式换算）；校验失败时 out 置为目标币种的零金额。
 *
 * @param in  输入金额（币种须为 r.from_currency）
 * @param r   汇率乘数
 * @param out 输出金额（币种为 r.to_currency），不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 参数非法或币种不匹配；
 *         其余为 decimal_mul/round 的错误码
 */
decimal_err_t
rate_convert_money(money_t in, rate_t r, money_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (!currency_equals(in.currency, r.from_currency)) {
        *out = money_zero(r.to_currency);
        return DECIMAL_ERR_INVALID_ARG; /* 输入币种与汇率源币种不匹配 */
    }

    decimal_t     total;
    decimal_err_t err = decimal_mul(in.amount, r.factor, &total);
    if (err != DECIMAL_OK) {
        return err;
    }

    /* 按目标币种精度舍入，确保结果符合该币种最小货币单位 */
    uint8_t   prec = currency_precision(r.to_currency);
    decimal_t rounded;
    decimal_round(total, (int32_t)prec, ROUND_HALF_UP, &rounded);

    out->amount = rounded;
    out->currency = r.to_currency;
    return DECIMAL_OK;
}

/**
 * @brief 求倒数汇率（from → to 变为 to → from）
 *
 * 计算公式：out.factor = round(1 / r.factor, scale)，币种方向互换。
 * scale <= 0 时回退为 6 位小数；factor 为 0 时返回除零错误，
 * out 置为反向的单位汇率（factor=1）作为安全占位。
 *
 * @param r     原汇率
 * @param scale 倒数的小数位数（<= 0 时按 6 处理）
 * @param out   输出反向汇率，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         DECIMAL_ERR_DIV_BY_ZERO 原 factor 为 0；其余为定点运算错误码
 */
decimal_err_t
rate_invert(rate_t r, int32_t scale, rate_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (decimal_is_zero(r.factor)) {
        *out = rate_one(r.to_currency, r.from_currency);
        return DECIMAL_ERR_DIV_BY_ZERO;
    }
    if (scale <= 0) {
        scale = 6;
    }

    decimal_t     one = decimal_one();
    decimal_t     inv;
    decimal_err_t err = decimal_div(one, r.factor, scale, ROUND_HALF_UP, &inv);
    if (err != DECIMAL_OK) {
        return err;
    }

    out->factor = inv;
    out->from_currency = r.to_currency;
    out->to_currency = r.from_currency;
    return DECIMAL_OK;
}

/**
 * @brief 汇率链式相乘，推导 A → C 的直接汇率
 *
 * 计算公式：out.factor = round(a_to_b.factor * b_to_c.factor, scale)
 *
 * 前置校验：a_to_b.to_currency 必须与 b_to_c.from_currency 一致，
 * 否则无法串联，返回 DECIMAL_ERR_INVALID_ARG 并置为单位汇率占位。
 * scale <= 0 时回退为 6 位小数。
 *
 * @param a_to_b     第一段汇率（A → B）
 * @param b_to_c     第二段汇率（B → C）
 * @param scale      结果小数位数（<= 0 时按 6 处理）
 * @param out_a_to_c 输出合成汇率（A → C），不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 参数非法或币种链断裂；
 *         其余为 decimal_mul/round 的错误码
 */
decimal_err_t
rate_chain(rate_t a_to_b, rate_t b_to_c, int32_t scale, rate_t* out_a_to_c)
{
    if (!out_a_to_c) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (!currency_equals(a_to_b.to_currency, b_to_c.from_currency)) {
        *out_a_to_c = rate_one(a_to_b.from_currency, b_to_c.to_currency);
        return DECIMAL_ERR_INVALID_ARG; /* 汇率链中间币种不一致 */
    }
    if (scale <= 0) {
        scale = 6;
    }

    decimal_t     product;
    decimal_err_t err = decimal_mul(a_to_b.factor, b_to_c.factor, &product);
    if (err != DECIMAL_OK) {
        return err;
    }

    decimal_t rounded;
    decimal_round(product, scale, ROUND_HALF_UP, &rounded);

    out_a_to_c->factor = rounded;
    out_a_to_c->from_currency = a_to_b.from_currency;
    out_a_to_c->to_currency = b_to_c.to_currency;
    return DECIMAL_OK;
}

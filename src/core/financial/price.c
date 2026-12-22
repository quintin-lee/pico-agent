#include "core/financial/price.h"

/**
 * @file price.c
 * @brief 单价类型（price_t）的实现与「价格 × 份额 / 金额 ÷ 份额」互算
 *
 * price_t = 定点单价 + 计价币种。它把「每股/每份多少钱」表达为带币种语义的值，
 * 并在与 quantity_t 组合时产出 money_t。所有中间计算保持定点精度，
 * 仅在产出金额时按币种精度舍入。
 */

/**
 * @brief 构造指定币种的零单价
 *
 * @param cur 计价币种
 * @return 单价为 0 的 price_t
 */
price_t
price_zero(currency_t cur)
{
    price_t p = {.unit_price = decimal_zero(), .currency = cur};
    return p;
}

/**
 * @brief 由定点数直接构造单价（不做舍入）
 *
 * @param d   定点单价
 * @param cur 计价币种
 * @return 组合后的 price_t
 */
price_t
price_from_decimal(decimal_t d, currency_t cur)
{
    price_t p = {.unit_price = d, .currency = cur};
    return p;
}

/**
 * @brief 从字符串解析单价（币种由调用方指定）
 *
 * @param str 单价字符串，如 "19.99"
 * @param cur 计价币种
 * @param out 输出 price_t，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         其余为 decimal_from_string() 的错误码
 */
decimal_err_t
price_from_string(const char* str, currency_t cur, price_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    decimal_t     d;
    decimal_err_t err = decimal_from_string(str, &d);
    if (err != DECIMAL_OK) {
        return err;
    }
    out->unit_price = d;
    out->currency = cur;
    return DECIMAL_OK;
}

/**
 * @brief 由 double 构造单价，保留调用方指定的小数位
 *
 * 与 money_from_double 不同，单价的小数位不由币种决定——证券报价可能需要
 * 4 位以上小数（如基金净值），因此 scale 由调用方显式给出。
 *
 * @param d     浮点单价
 * @param scale 小数位数（0-18）
 * @param cur   计价币种
 * @param out   输出 price_t，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         其余为 decimal_from_double() 的错误码
 */
decimal_err_t
price_from_double(double d, int32_t scale, currency_t cur, price_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    decimal_t     dec;
    decimal_err_t err = decimal_from_double(d, scale, &dec);
    if (err != DECIMAL_OK) {
        return err;
    }
    out->unit_price = dec;
    out->currency = cur;
    return DECIMAL_OK;
}

/**
 * @brief 单价转 double（仅用于展示/DTO 边界）
 *
 * @param p 单价
 * @return 浮点数近似值
 */
double
price_to_double(price_t p)
{
    return decimal_to_double(p.unit_price);
}

/**
 * @brief 按内部原始 scale 将单价格式化为字符串
 *
 * @param p        单价
 * @param buf      输出缓冲区
 * @param buf_size 缓冲区容量
 * @return 写入字符数；缓冲区不足时按 snprintf 语义返回「完整字符串所需长度」（可能 >= buf_size），调用方需据此扩容
 */
int
price_to_string(price_t p, char* buf, size_t buf_size)
{
    return decimal_to_string(p.unit_price, buf, buf_size);
}

/**
 * @brief 按指定 scale 将单价格式化为定点字符串
 *
 * @param p        单价
 * @param scale    目标小数位数
 * @param buf      输出缓冲区
 * @param buf_size 缓冲区容量
 * @return 写入字符数；缓冲区不足时按 snprintf 语义返回「完整字符串所需长度」（可能 >= buf_size），调用方需据此扩容
 */
int
price_to_string_fixed(price_t p, int32_t scale, char* buf, size_t buf_size)
{
    return decimal_to_string_fixed(p.unit_price, scale, buf, buf_size);
}

/**
 * @brief 单价比较（币种不同时按「是否未指定币种」给出确定性顺序）
 *
 * 币种相同时比较数值；币种不同时不进行跨币种报价比较，
 * 而是把未指定币种（CURRENCY_NONE）排在前面，其余返回 1。
 *
 * @param a 第一个单价
 * @param b 第二个单价
 * @return <0 / 0 / >0 分别表示 a 小于 / 等于 / 大于 b
 */
int
price_cmp(price_t a, price_t b)
{
    if (!currency_equals(a.currency, b.currency)) {
        return currency_equals(a.currency, CURRENCY_NONE) ? -1 : 1;
    }
    return decimal_cmp(a.unit_price, b.unit_price);
}

/**
 * @brief 计算成交额 = 单价 × 份额，并按币种精度舍入
 *
 * 这是交易写入路径的核心算子：买入金额 = 成交价 × 买入份额。
 * 中间乘积保留全部精度，最后一次性按 ROUND_HALF_UP 舍入到货币最小单位，
 * 避免逐位舍入累积误差。输出金额的币种取单价的币种。
 *
 * @param p   单价
 * @param q   份额
 * @param out 输出金额，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         其余为 decimal_mul/round 的错误码
 */
decimal_err_t
price_times_quantity(price_t p, quantity_t q, money_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    decimal_t     total_amt;
    decimal_err_t err = decimal_mul(p.unit_price, q.units, &total_amt);
    if (err != DECIMAL_OK) {
        return err;
    }

    /* 舍入到计价币种的标准精度（如 CNY 2 位、BTC 8 位） */
    uint8_t   prec = currency_precision(p.currency);
    decimal_t rounded;
    err = decimal_round(total_amt, (int32_t)prec, ROUND_HALF_UP, &rounded);
    if (err != DECIMAL_OK) {
        return err;
    }

    out->amount = rounded;
    out->currency = p.currency;
    return DECIMAL_OK;
}

/**
 * @brief 反算单价 = 金额 ÷ 份额（如已知总成本与份额求单位成本）
 *
 * 分母为 0 时返回 DECIMAL_ERR_DIV_BY_ZERO，out 置为零价。
 * scale <= 0 时回退为 4 位小数，保证份额除不尽时仍有足够精度。
 *
 * @param m     金额（分子）
 * @param q     份额（分母，不可为 0）
 * @param scale 单价小数位数（<= 0 时按 4 处理）
 * @param mode  舍入模式
 * @param out   输出单价，币种继承 m，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         DECIMAL_ERR_DIV_BY_ZERO 份额为 0；其余为定点运算错误码
 */
decimal_err_t
money_div_quantity(money_t m, quantity_t q, int32_t scale, round_mode_t mode, price_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (quantity_is_zero(q)) {
        *out = price_zero(m.currency);
        return DECIMAL_ERR_DIV_BY_ZERO;
    }
    if (scale <= 0) {
        scale = 4;
    }

    decimal_t     res;
    decimal_err_t err = decimal_div(m.amount, q.units, scale, mode, &res);
    if (err != DECIMAL_OK) {
        return err;
    }

    out->unit_price = res;
    out->currency = m.currency;
    return DECIMAL_OK;
}

/**
 * @brief 反算份额 = 金额 ÷ 单价（如已知投入金额与成交价求买入份额）
 *
 * 前置校验：
 * - 金额与单价币种必须一致，否则返回 DECIMAL_ERR_INVALID_ARG；
 * - 单价不能为 0，否则返回 DECIMAL_ERR_DIV_BY_ZERO；
 * - scale <= 0 时回退为 4 位小数。
 *
 * @param m     金额（分子）
 * @param p     单价（分母，币种须与 m 一致且非零）
 * @param scale 份额小数位数（<= 0 时按 4 处理）
 * @param mode  舍入模式
 * @param out   输出份额，不可为 NULL
 * @return DECIMAL_OK 成功；其余为上述参数/定点运算错误码
 */
decimal_err_t
money_div_price(money_t m, price_t p, int32_t scale, round_mode_t mode, quantity_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (!currency_equals(m.currency, p.currency)) {
        *out = quantity_zero();
        return DECIMAL_ERR_INVALID_ARG; /* 币种不一致，拒绝相除 */
    }
    if (decimal_is_zero(p.unit_price)) {
        *out = quantity_zero();
        return DECIMAL_ERR_DIV_BY_ZERO;
    }
    if (scale <= 0) {
        scale = 4;
    }

    decimal_t     res;
    decimal_err_t err = decimal_div(m.amount, p.unit_price, scale, mode, &res);
    if (err != DECIMAL_OK) {
        return err;
    }

    out->units = res;
    return DECIMAL_OK;
}

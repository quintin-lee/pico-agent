#include "core/financial/money.h"
#include <stdio.h>
#include <string.h>

/**
 * @file money.c
 * @brief 带币种金额类型（money_t）的构造、转换与运算实现
 *
 * money_t = decimal_t 金额 + currency_t 币种。所有算术最终委托 decimal.c 的
 * 128 位定点数完成，本层额外负责：
 * - 币种一致性校验（不同币种禁止直接加减）；
 * - 按币种精度自动舍入（如 JPY 保留 0 位、BTC 保留 8 位）；
 * - 比较运算中不同币种按代码字典序排序，避免无意义的数值比较。
 */

/**
 * @brief 构造指定币种的零金额
 *
 * @param cur 币种
 * @return 金额为 0、币种为 cur 的 money_t
 */
money_t
money_zero(currency_t cur)
{
    money_t m = {.amount = decimal_zero(), .currency = cur};
    return m;
}

/**
 * @brief 由定点数金额与币种构造 money_t（不做任何舍入或校验）
 *
 * 适合调用方已经持有精确 decimal_t 的场景，例如从数据库读回的原始金额。
 *
 * @param amt 定点数金额
 * @param cur 币种
 * @return 组合后的 money_t
 */
money_t
money_from_decimal(decimal_t amt, currency_t cur)
{
    money_t m = {.amount = amt, .currency = cur};
    return m;
}

/**
 * @brief 从十进制字符串解析金额（币种由调用方指定）
 *
 * 字符串格式与 decimal_from_string() 一致，支持可选正负号、小数点。
 * 解析失败时 out 保持未定义状态，调用方不应使用。
 *
 * @param str 金额字符串，如 "19.99"、"-0.01"
 * @param cur 币种
 * @param out 输出 money_t，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 参数为空；
 *         其余为 decimal_from_string() 的错误码（如 DECIMAL_ERR_PARSE）
 */
decimal_err_t
money_from_string(const char* str, currency_t cur, money_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    decimal_t     amt;
    decimal_err_t err = decimal_from_string(str, &amt);
    if (err != DECIMAL_OK) {
        return err;
    }
    out->amount = amt;
    out->currency = cur;
    return DECIMAL_OK;
}

/**
 * @brief 由 int64 整数构造金额（整数部分，小数位为 0）
 *
 * @param val 整数金额
 * @param cur 币种
 * @param out 输出 money_t，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空
 */
decimal_err_t
money_from_int(int64_t val, currency_t cur, money_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    out->amount = decimal_from_int(val);
    out->currency = cur;
    return DECIMAL_OK;
}

/**
 * @brief 由 double 构造金额，按币种精度自动确定 scale
 *
 * 这是为兼容外部 JSON/浮点数据源提供的边界转换入口。scale 取自币种元数据
 * （如 CNY → 2、JPY → 0、BTC → 8），因此不同币种对同一 double 的舍入粒度不同。
 * 业务内部应优先使用定点数运算，避免重复引入浮点误差。
 *
 * @param d   浮点金额
 * @param cur 币种（决定 scale）
 * @param out 输出 money_t，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         其余为 decimal_from_double() 的错误码
 */
decimal_err_t
money_from_double(double d, currency_t cur, money_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    uint8_t       prec = currency_precision(cur);
    decimal_t     amt;
    decimal_err_t err = decimal_from_double(d, (int32_t)prec, &amt);
    if (err != DECIMAL_OK) {
        return err;
    }
    out->amount = amt;
    out->currency = cur;
    return DECIMAL_OK;
}

/**
 * @brief 将金额转换为 double（仅用于 JSON DTO 输出边界）
 *
 * 转换会丢失定点精度，禁止把返回值再作为业务计算输入。
 *
 * @param m 金额
 * @return 浮点数近似值
 */
double
money_to_double(money_t m)
{
    return decimal_to_double(m.amount);
}

/**
 * @brief 按币种精度将金额格式化为定点字符串
 *
 * 例如 CNY 的 19.9 会输出 "19.90"，JPY 的 100 会输出 "100"。
 *
 * @param m        金额
 * @param buf      输出缓冲区
 * @param buf_size 缓冲区容量
 * @return 写入字符数（不含结尾 '\0'）；缓冲区不足时按 snprintf 语义返回「完整字符串所需长度」（可能 >= buf_size），调用方需据此扩容
 */
int
money_to_string(money_t m, char* buf, size_t buf_size)
{
    uint8_t prec = currency_precision(m.currency);
    return decimal_to_string_fixed(m.amount, (int32_t)prec, buf, buf_size);
}

/**
 * @brief 金额加法（要求两边币种一致）
 *
 * 币种不一致时返回 DECIMAL_ERR_INVALID_ARG，并将 out 置为左操作数的零金额，
 * 防止调用方误用上一次的结果。绝不进行隐式汇率换算——跨币种必须显式走 rate_t。
 *
 * @param a   左操作数
 * @param b   右操作数
 * @param out 输出结果，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 参数非法或币种不匹配；
 *         其余为 decimal_add() 的错误码（如溢出）
 */
decimal_err_t
money_add(money_t a, money_t b, money_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (!currency_equals(a.currency, b.currency)) {
        *out = money_zero(a.currency);
        return DECIMAL_ERR_INVALID_ARG; /* 币种不一致，拒绝相加 */
    }

    decimal_t     res;
    decimal_err_t err = decimal_add(a.amount, b.amount, &res);
    if (err != DECIMAL_OK) {
        return err;
    }

    out->amount = res;
    out->currency = a.currency;
    return DECIMAL_OK;
}

/**
 * @brief 金额减法（要求两边币种一致）
 *
 * 错误处理规则与 money_add() 完全相同：币种不匹配时返回参数错误并清零 out。
 *
 * @param a   被减数
 * @param b   减数
 * @param out 输出结果，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 参数非法或币种不匹配；
 *         其余为 decimal_sub() 的错误码
 */
decimal_err_t
money_sub(money_t a, money_t b, money_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (!currency_equals(a.currency, b.currency)) {
        *out = money_zero(a.currency);
        return DECIMAL_ERR_INVALID_ARG; /* 币种不一致，拒绝相减 */
    }

    decimal_t     res;
    decimal_err_t err = decimal_sub(a.amount, b.amount, &res);
    if (err != DECIMAL_OK) {
        return err;
    }

    out->amount = res;
    out->currency = a.currency;
    return DECIMAL_OK;
}

/**
 * @brief 金额比较（用于排序，语义上区分正负）
 *
 * 币种不同时不比较数值大小，而是按币种代码做大小写不敏感的字符串比较，
 * 从而在不同币种间建立稳定、确定性的全序（常见于报表排序）。
 * 币种相同时才比较定点金额本身。
 *
 * @param a 第一个金额
 * @param b 第二个金额
 * @return <0 表示 a < b；0 表示相等；>0 表示 a > b
 */
int
money_cmp(money_t a, money_t b)
{
    if (!currency_equals(a.currency, b.currency)) {
        return strcasecmp(currency_code(&a.currency), currency_code(&b.currency));
    }
    return decimal_cmp(a.amount, b.amount);
}

/**
 * @brief 返回金额的绝对值（保持币种不变）
 *
 * @param m 金额
 * @return |m|，币种与 m 相同
 */
money_t
money_abs(money_t m)
{
    m.amount = decimal_abs(m.amount);
    return m;
}

/**
 * @brief 返回金额的相反数（保持币种不变）
 *
 * @param m 金额
 * @return -m，币种与 m 相同
 */
money_t
money_neg(money_t m)
{
    m.amount = decimal_neg(m.amount);
    return m;
}

/**
 * @brief 判断金额是否为零
 *
 * @param m 金额
 * @return true 表示数值为 0（与币种无关）
 */
bool
money_is_zero(money_t m)
{
    return decimal_is_zero(m.amount);
}

/**
 * @brief 判断金额是否为负
 *
 * @param m 金额
 * @return true 表示数值小于 0
 */
bool
money_is_negative(money_t m)
{
    return decimal_is_negative(m.amount);
}

/**
 * @brief 判断金额是否为正
 *
 * @param m 金额
 * @return true 表示数值大于 0
 */
bool
money_is_positive(money_t m)
{
    return decimal_is_positive(m.amount);
}

/**
 * @brief 按币种精度与指定舍入模式对金额舍入
 *
 * 例如 CNY 的 19.999 使用 ROUND_HALF_UP 舍入后为 20.00；
 * 该函数是 money_from_double / price_times_quantity / rate_convert_money
 * 等路径共用的「币种精度归一化」步骤。
 *
 * @param m    原金额
 * @param mode 舍入模式（见 round_mode_t）
 * @param out  输出金额，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 参数非法；
 *         其余为 decimal_round() 的错误码
 */
decimal_err_t
money_round(money_t m, round_mode_t mode, money_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    uint8_t       prec = currency_precision(m.currency);
    decimal_t     rounded;
    decimal_err_t err = decimal_round(m.amount, (int32_t)prec, mode, &rounded);
    if (err != DECIMAL_OK) {
        return err;
    }
    out->amount = rounded;
    out->currency = m.currency;
    return DECIMAL_OK;
}

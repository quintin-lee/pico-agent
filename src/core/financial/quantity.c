#include "core/financial/quantity.h"

/**
 * @file quantity.c
 * @brief 份额/数量类型（quantity_t）的实现
 *
 * quantity_t 是对 decimal_t 的薄封装，用于表达「持有多少份/股/枚」。
 * 把它与 money_t / price_t 区分开可以防止「金额与份额相加」这类语义错误，
 * 即使底层都是定点数，类型系统层面也提供了额外约束。
 */

/**
 * @brief 构造零份额
 *
 * @return units 为 0 的 quantity_t
 */
quantity_t
quantity_zero(void)
{
    quantity_t q = {.units = decimal_zero()};
    return q;
}

/**
 * @brief 由定点数直接构造份额（不做校验或舍入）
 *
 * @param d 定点份额数值
 * @return 组合后的 quantity_t
 */
quantity_t
quantity_from_decimal(decimal_t d)
{
    quantity_t q = {.units = d};
    return q;
}

/**
 * @brief 从字符串解析份额
 *
 * @param str 份额字符串，如 "12.5"
 * @param out 输出 quantity_t，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         其余为 decimal_from_string() 的错误码
 */
decimal_err_t
quantity_from_string(const char* str, quantity_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    decimal_t     d;
    decimal_err_t err = decimal_from_string(str, &d);
    if (err != DECIMAL_OK) {
        return err;
    }
    out->units = d;
    return DECIMAL_OK;
}

/**
 * @brief 由 double 构造份额
 *
 * @param d     浮点份额
 * @param scale 小数位数（0-18）
 * @param out   输出 quantity_t，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         其余为 decimal_from_double() 的错误码
 */
decimal_err_t
quantity_from_double(double d, int32_t scale, quantity_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    decimal_t     dec;
    decimal_err_t err = decimal_from_double(d, scale, &dec);
    if (err != DECIMAL_OK) {
        return err;
    }
    out->units = dec;
    return DECIMAL_OK;
}

/**
 * @brief 份额转 double（仅用于展示/DTO 边界）
 *
 * @param q 份额
 * @return 浮点数近似值
 */
double
quantity_to_double(quantity_t q)
{
    return decimal_to_double(q.units);
}

/**
 * @brief 按内部原始 scale 将份额格式化为字符串
 *
 * @param q        份额
 * @param buf      输出缓冲区
 * @param buf_size 缓冲区容量
 * @return 写入字符数；缓冲区不足时按 snprintf 语义返回「完整字符串所需长度」（可能 >= buf_size），调用方需据此扩容
 */
int
quantity_to_string(quantity_t q, char* buf, size_t buf_size)
{
    return decimal_to_string(q.units, buf, buf_size);
}

/**
 * @brief 按指定 scale 将份额格式化为定点字符串
 *
 * @param q        份额
 * @param scale    目标小数位数
 * @param buf      输出缓冲区
 * @param buf_size 缓冲区容量
 * @return 写入字符数；缓冲区不足时按 snprintf 语义返回「完整字符串所需长度」（可能 >= buf_size），调用方需据此扩容
 */
int
quantity_to_string_fixed(quantity_t q, int32_t scale, char* buf, size_t buf_size)
{
    return decimal_to_string_fixed(q.units, scale, buf, buf_size);
}

/**
 * @brief 份额加法（用于加仓后累计持仓）
 *
 * @param a   初始份额
 * @param b   增加份额
 * @param out 输出 q = a + b，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         其余为 decimal_add() 的错误码（如超出 128 位范围）
 */
decimal_err_t
quantity_add(quantity_t a, quantity_t b, quantity_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    decimal_t     res;
    decimal_err_t err = decimal_add(a.units, b.units, &res);
    if (err != DECIMAL_OK) {
        return err;
    }
    out->units = res;
    return DECIMAL_OK;
}

/**
 * @brief 份额减法（用于减仓后扣减持仓）
 *
 * 注意：本函数只做数学减法，不检查「余额是否充足」；业务层的持仓充足性
 * 校验应在调用前或调用后显式完成（如 ledger_calc_sell_position）。
 *
 * @param a   初始份额
 * @param b   减少份额
 * @param out 输出 q = a - b，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         其余为 decimal_sub() 的错误码
 */
decimal_err_t
quantity_sub(quantity_t a, quantity_t b, quantity_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    decimal_t     res;
    decimal_err_t err = decimal_sub(a.units, b.units, &res);
    if (err != DECIMAL_OK) {
        return err;
    }
    out->units = res;
    return DECIMAL_OK;
}

/**
 * @brief 比较两个份额大小
 *
 * @param a 第一个份额
 * @param b 第二个份额
 * @return <0 / 0 / >0 分别表示 a 小于 / 等于 / 大于 b
 */
int
quantity_cmp(quantity_t a, quantity_t b)
{
    return decimal_cmp(a.units, b.units);
}

/**
 * @brief 判断份额是否为 0
 *
 * @param q 份额
 * @return true 表示数值为 0
 */
bool
quantity_is_zero(quantity_t q)
{
    return decimal_is_zero(q.units);
}

/**
 * @brief 判断份额是否为负
 *
 * 正常持仓不应为负；该函数可用于检测异常数据或做卖出前校验。
 *
 * @param q 份额
 * @return true 表示数值小于 0
 */
bool
quantity_is_negative(quantity_t q)
{
    return decimal_is_negative(q.units);
}

/**
 * @brief 判断份额是否为正
 *
 * @param q 份额
 * @return true 表示数值大于 0
 */
bool
quantity_is_positive(quantity_t q)
{
    return decimal_is_positive(q.units);
}

/**
 * @brief 返回份额的绝对值
 *
 * @param q 份额
 * @return |q|
 */
quantity_t
quantity_abs(quantity_t q)
{
    q.units = decimal_abs(q.units);
    return q;
}

/**
 * @brief 返回份额的相反数
 *
 * @param q 份额
 * @return -q
 */
quantity_t
quantity_neg(quantity_t q)
{
    q.units = decimal_neg(q.units);
    return q;
}

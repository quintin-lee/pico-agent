#include "core/financial/percentage.h"

/**
 * @file percentage.c
 * @brief 百分比类型（percentage_t）的构造与运算实现
 *
 * 约定：percentage_t 内部保存的是「百分数值」本身，而非比率。
 * 例如 15% 存为 15（scale=2 时为 1500），计算时再除以 100 得到比率 0.15。
 * 所有运算基于定点数，避免浮点百分比累加产生误差。
 */

/**
 * @brief 构造 0%（内部 mantissa 为 0）
 *
 * @return 数值为 0 的百分比对象
 */
percentage_t
percentage_zero(void)
{
    percentage_t p = {.percent = decimal_zero()};
    return p;
}

/**
 * @brief 由定点数直接构造百分比（不缩放）
 *
 * 调用方需保证传入的 decimal_t 表示的是百分数值本身（如 5 表示 5%）。
 *
 * @param pct 百分数值
 * @return 百分比对象
 */
percentage_t
percentage_from_decimal(decimal_t pct)
{
    percentage_t p = {.percent = pct};
    return p;
}

/**
 * @brief 从字符串解析百分比
 *
 * @param str 百分比数值字符串（如 "7.5" 表示 7.5%，不带 '%' 符号）
 * @param out 输出百分比对象，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         其余为 decimal_from_string() 的错误码
 */
decimal_err_t
percentage_from_string(const char* str, percentage_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    decimal_t     d;
    decimal_err_t err = decimal_from_string(str, &d);
    if (err != DECIMAL_OK) {
        return err;
    }
    out->percent = d;
    return DECIMAL_OK;
}

/**
 * @brief 由 double 构造百分比
 *
 * @param d     浮点百分数值（如 7.5 表示 7.5%）
 * @param scale 小数位数（0-18）
 * @param out   输出百分比对象，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 输出指针为空；
 *         其余为 decimal_from_double() 的错误码
 */
decimal_err_t
percentage_from_double(double d, int32_t scale, percentage_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    decimal_t     dec;
    decimal_err_t err = decimal_from_double(d, scale, &dec);
    if (err != DECIMAL_OK) {
        return err;
    }
    out->percent = dec;
    return DECIMAL_OK;
}

/**
 * @brief 百分比转 double（仅用于展示/DTO 边界）
 *
 * @param p 百分比对象
 * @return 浮点百分数值
 */
double
percentage_to_double(percentage_t p)
{
    return decimal_to_double(p.percent);
}

/**
 * @brief 按内部原始 scale 将百分比格式化为字符串
 *
 * @param p        百分比对象
 * @param buf      输出缓冲区
 * @param buf_size 缓冲区容量
 * @return 写入字符数；缓冲区不足时按 snprintf 语义返回「完整字符串所需长度」（可能 >= buf_size），调用方需据此扩容
 */
int
percentage_to_string(percentage_t p, char* buf, size_t buf_size)
{
    return decimal_to_string(p.percent, buf, buf_size);
}

/**
 * @brief 按指定 scale 将百分比格式化为定点字符串
 *
 * @param p        百分比对象
 * @param scale    目标小数位数
 * @param buf      输出缓冲区
 * @param buf_size 缓冲区容量
 * @return 写入字符数；缓冲区不足时按 snprintf 语义返回「完整字符串所需长度」（可能 >= buf_size），调用方需据此扩容
 */
int
percentage_to_string_fixed(percentage_t p, int32_t scale, char* buf, size_t buf_size)
{
    return decimal_to_string_fixed(p.percent, scale, buf, buf_size);
}

/**
 * @brief 比较两个百分比大小
 *
 * @param a 第一个百分比
 * @param b 第二个百分比
 * @return <0 / 0 / >0 分别表示 a 小于 / 等于 / 大于 b
 */
int
percentage_cmp(percentage_t a, percentage_t b)
{
    return decimal_cmp(a.percent, b.percent);
}

/**
 * @brief 计算「金额 in 的 p 百分比」是多少
 *
 * 计算步骤（全程定点数）：
 * 1. ratio = p.percent / 100，保留 8 位小数、ROUND_HALF_UP；
 * 2. total = in.amount * ratio；
 * 3. 按 in 的币种精度舍入（ROUND_HALF_UP）；
 * 4. 输出金额币种与 in 保持一致。
 *
 * 典型用途：手续费 = 交易金额 * 费率（如 0.1%），利息 = 本金 * 年化利率。
 *
 * @param in  原始金额
 * @param p   百分比（如 7.5 表示取 7.5%）
 * @param out 输出结果金额，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 参数非法；
 *         其余为 decimal_div/mul/round 的错误码
 */
decimal_err_t
percentage_apply(money_t in, percentage_t p, money_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }

    /* 将百分数转换为比率：p.percent / 100，保留 8 位小数 */
    decimal_t     hundred = decimal_from_int(100);
    decimal_t     ratio;
    decimal_err_t err = decimal_div(p.percent, hundred, 8, ROUND_HALF_UP, &ratio);
    if (err != DECIMAL_OK) {
        return err;
    }

    /* 金额乘以比率得到原始结果 */
    decimal_t total;
    err = decimal_mul(in.amount, ratio, &total);
    if (err != DECIMAL_OK) {
        return err;
    }

    /* 按币种精度舍入到最小货币单位（如人民币分） */
    uint8_t   prec = currency_precision(in.currency);
    decimal_t rounded;
    decimal_round(total, (int32_t)prec, ROUND_HALF_UP, &rounded);

    out->amount = rounded;
    out->currency = in.currency;
    return DECIMAL_OK;
}

/**
 * @brief 计算 part 占 whole 的百分比
 *
 * 计算步骤：
 * 1. 校验 whole 非零，否则返回 DECIMAL_ERR_DIV_BY_ZERO，out 置为 0%；
 * 2. scale <= 0 时回退为 2 位小数；
 * 3. 以 scale + 2 的精度先算 ratio = part / whole（多留 2 位中间精度，
 *    因为随后要乘 100，避免提前舍入导致结果偏差）；
 * 4. pct = ratio * 100，再按 scale 与指定模式舍入。
 *
 * 典型用途：收益率 = 盈亏 / 成本 * 100%，仓位占比 = 持仓市值 / 总资产 * 100%。
 *
 * @param part  部分金额
 * @param whole 整体金额（作为分母，不可为 0）
 * @param scale 结果小数位数（<= 0 时按 2 处理）
 * @param mode  舍入模式
 * @param out   输出百分比对象，不可为 NULL
 * @return DECIMAL_OK 成功；DECIMAL_ERR_INVALID_ARG 参数非法；
 *         DECIMAL_ERR_DIV_BY_ZERO 分母为 0；其余为定点运算错误码
 */
decimal_err_t
percentage_calc(money_t part, money_t whole, int32_t scale, round_mode_t mode, percentage_t* out)
{
    if (!out) {
        return DECIMAL_ERR_INVALID_ARG;
    }
    if (money_is_zero(whole)) {
        *out = percentage_zero();
        return DECIMAL_ERR_DIV_BY_ZERO;
    }
    if (scale <= 0) {
        scale = 2;
    }

    /* 先以 scale+2 的精度计算比率，给乘 100 预留中间精度 */
    decimal_t     ratio;
    int32_t       calc_scale = scale + 2;
    decimal_err_t err = decimal_div(part.amount, whole.amount, calc_scale, mode, &ratio);
    if (err != DECIMAL_OK) {
        return err;
    }

    decimal_t hundred = decimal_from_int(100);
    decimal_t pct;
    err = decimal_mul(ratio, hundred, &pct);
    if (err != DECIMAL_OK) {
        return err;
    }

    decimal_t rounded;
    decimal_round(pct, scale, mode, &rounded);

    out->percent = rounded;
    return DECIMAL_OK;
}

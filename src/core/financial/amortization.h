#pragma once

#include "core/financial/currency.h"
#include "core/financial/decimal.h"
#include "core/financial/money.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file amortization.h
 * @brief 128 位定点贷款/分期摊还数学核与账单周期推进引擎
 *
 * 全程基于 decimal_t / money_t 执行精确十进制运算，通过尾期调平确保各期本金之和严格等于总本金。
 */

#define MF_AMORT_MAX_PERIODS 600

/**
 * @brief 摊还计息方式枚举
 */
typedef enum {
    MF_AMORT_NONE = 0,                  /**< 无摊还（订阅/固定周期支出） */
    MF_AMORT_EQUAL_INSTALLMENT = 1,     /**< 等额本息（PMT 固定月供） */
    MF_AMORT_EQUAL_PRINCIPAL = 2,       /**< 等额本金（每期本金固定，利息逐期递减） */
    MF_AMORT_INTEREST_ONLY = 3,         /**< 先息后本（前 N-1 期仅付息，末期还本付息） */
    MF_AMORT_FIXED_FEE_INSTALLMENT = 4, /**< 固定费率分期（等额本金 + 每期固定费率手续费） */
} mf_amort_method_t;

/**
 * @brief 摊还试算输入参数
 */
typedef struct {
    money_t           principal;       /**< 本金或单期订阅金额 */
    decimal_t         annual_rate_pct; /**< 年利率(%)；固定费率分期时为每期费率(%) */
    int               total_periods;   /**< 总期数（1..600） */
    mf_amort_method_t method;          /**< 摊还方式 */
    char              start_date[16];  /**< 首期日期 YYYY-MM-DD */
    char frequency[24]; /**< 频次: weekly, biweekly, monthly, quarterly, semi_annual, annual */
    int  day_of_period; /**< 扣款日（1-31，周频 1-7；0 则沿用 start_date 日期） */
} mf_amort_params_t;

/**
 * @brief 单期摊还明细
 */
typedef struct {
    int     period_no;           /**< 期号（从 1 开始） */
    char    due_date[16];        /**< 计划到期日 YYYY-MM-DD */
    money_t principal;           /**< 本期本金 */
    money_t interest;            /**< 本期利息 */
    money_t fee;                 /**< 本期手续费 / 订阅费 */
    money_t total;               /**< 本期应付合计 */
    money_t remaining_principal; /**< 本期还清后剩余本金 */
} mf_amort_period_t;

/**
 * @brief 摊还计划汇总统计
 */
typedef struct {
    money_t principal_total;     /**< 总本金 */
    money_t interest_total;      /**< 总利息 */
    money_t fee_total;           /**< 总手续费 */
    money_t repayment_total;     /**< 还款总额 */
    money_t first_period_amount; /**< 首期应付金额 */
    money_t last_period_amount;  /**< 末期应付金额 */
} mf_amort_summary_t;

/**
 * @brief 字符串解析为摊还枚举
 */
bool mf_amort_method_from_str(const char* s, mf_amort_method_t* out);

/**
 * @brief 摊还枚举转规范字符串
 */
const char* mf_amort_method_to_str(mf_amort_method_t method);

/**
 * @brief 判断频次字符串是否合法
 */
bool mf_amort_is_valid_frequency(const char* frequency);

/**
 * @brief 纯日历计算向前推进 step 个周期后的到期日（处理大小月与闰年 2 月钳位）
 *
 * @param base_ymd      起始日期 YYYY-MM-DD
 * @param frequency     频次
 * @param day_of_period 目标日（1-31；<=0 时沿用 base_ymd 的日）
 * @param step          推进步数（>= 0）
 * @param out_ymd       输出缓冲（建议 >= 16 字节）
 * @param out_cap       输出缓冲长度
 * @return 0 成功，-1 参数非法
 */
int mf_amort_next_due_date(const char* base_ymd,
                           const char* frequency,
                           int         day_of_period,
                           int         step,
                           char*       out_ymd,
                           size_t      out_cap);

/**
 * @brief 生成完整摊还期次表与汇总统计（严格尾期调平，零尾差）
 *
 * @param params      输入参数
 * @param out_periods 输出数组（可为 NULL 仅计算 summary）
 * @param max_periods 输出数组容量
 * @param out_count   输出实际生成期数（可为 NULL）
 * @param out_summary 输出汇总（可为 NULL）
 * @return 0 成功，-1 参数非法或溢出
 */
int mf_amort_generate_schedule(const mf_amort_params_t* params,
                               mf_amort_period_t*       out_periods,
                               size_t                   max_periods,
                               size_t*                  out_count,
                               mf_amort_summary_t*      out_summary);

/**
 * @brief 基于当前剩余本金与剩余期数计算单期本息/费用拆分（兼容存量贷款覆写与 LPR 重定价）
 *
 * @param params                      计划参数
 * @param period_no                   实际期号（>= 1）
 * @param current_remaining_principal 当前剩余本金（正数时以该值为准并按 remaining_periods 重算）
 * @param remaining_periods           剩余期数（>= 1）
 * @param out_period                  输出当期拆分
 * @return 0 成功，-1 参数非法
 */
int mf_amort_calc_period(const mf_amort_params_t* params,
                         int                      period_no,
                         money_t                  current_remaining_principal,
                         int                      remaining_periods,
                         mf_amort_period_t*       out_period);

#ifdef __cplusplus
}
#endif

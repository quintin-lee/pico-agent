#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 单个交易日净值与外部现金流输入（用于 TWRR 与风险指标计算）
 */
typedef struct mf_analytics_day_input {
    char   date[16];        /**< 日期 YYYY-MM-DD */
    double start_nav;       /**< 期初资产市值 V_{t-1} */
    double end_nav;         /**< 期末资产市值 V_t */
    double net_external_cf; /**< 当日净外部现金流（正=流入/买入，负=流出/卖出或现金分红） */
} mf_analytics_day_input_t;

/**
 * @brief TWRR 净值曲线输出点
 */
typedef struct mf_analytics_nav_point {
    char   date[16];         /**< 日期 YYYY-MM-DD */
    double nav_index;        /**< 归一化净值（基准 100.0） */
    double cumulative_pct;   /**< 累计收益率（%） */
    double daily_return_pct; /**< 当日收益率（%） */
    double drawdown_pct;     /**< 当日回撤（<= 0.0，%） */
    double market_value;     /**< 当日期末总市值（基准货币） */
    double net_cashflow;     /**< 当日净外部现金流（基准货币） */
} mf_analytics_nav_point_t;

/**
 * @brief TWRR 与组合风险统计汇总
 */
typedef struct mf_analytics_risk_summary {
    double twrr_pct;                  /**< 时间加权累计收益率（%） */
    double twrr_annualized_pct;       /**< 年化 TWRR（%） */
    double max_drawdown_pct;          /**< 最大回撤幅度（>= 0.0，%） */
    char   max_drawdown_peak_date[16];
    char   max_drawdown_trough_date[16];
    double annualized_volatility_pct; /**< 年化波动率（%） */
    double sharpe_ratio;              /**< 夏普比率 */
    int    trading_days;              /**< 有效投资日数量 */
    bool   annualized_valid;          /**< 观察跨度是否满足年化条件（>= 30 天） */
} mf_analytics_risk_summary_t;

/**
 * @brief XIRR 现金流节点（正=投资人流入/投入，负=收回/期末总市值）
 */
typedef struct mf_analytics_cashflow {
    char   date[16]; /**< YYYY-MM-DD */
    double amount;   /**< 现金流金额：投入为负，回收与期末估值为正 */
} mf_analytics_cashflow_t;

/**
 * @brief 市场指数历史收盘点
 */
typedef struct mf_analytics_benchmark_bar {
    char   date[16]; /**< YYYY-MM-DD */
    double close_price;
} mf_analytics_benchmark_bar_t;

/**
 * @brief 对齐后的基准指数收益曲线点（相对于观察期首日归一化至 100.0）
 */
typedef struct mf_analytics_benchmark_point {
    char   date[16];         /**< YYYY-MM-DD */
    double close_price;      /**< 原始收盘价 */
    double nav_index;        /**< 基准 100.0 归一化净值 */
    double cumulative_pct;   /**< 相对起点累计涨跌幅（%） */
    double excess_pct;       /**< 组合累计收益 - 基准累计收益（%） */
} mf_analytics_benchmark_point_t;

/**
 * @brief 计算两个 YYYY-MM-DD 日期之间的天数 (date_b - date_a)
 * @return 0 成功，-1 日期格式非法
 */
int mf_analytics_date_diff_days(const char* date_a, const char* date_b, int* out_days);

/**
 * @brief 在 YYYY-MM-DD 上增减天数，输出到 out_buf
 * @return 0 成功，-1 参数非法
 */
int mf_analytics_date_add_days(const char* date_str, int delta_days, char* out_buf, size_t out_sz);

/**
 * @brief 基于日频市值与外部现金流序列计算 TWRR 净值曲线与风险指标
 * @param days               已按日期升序排列的日序列
 * @param n_days             输入天数
 * @param risk_free_annual   年化无风险利率（小数，例如 0.02 表示 2%）
 * @param out_points         长度 >= n_days 的输出点数组（可为 NULL）
 * @param out_summary        输出汇总指标（不可为 NULL）
 * @return 0 成功，-1 参数非法
 */
int mf_analytics_calc_twrr_and_risk(const mf_analytics_day_input_t* days,
                                    size_t                          n_days,
                                    double                          risk_free_annual,
                                    mf_analytics_nav_point_t*       out_points,
                                    mf_analytics_risk_summary_t*    out_summary);

/**
 * @brief 计算不规则现金流年化内部收益率 XIRR（%）
 * @note  amount 遵循财务惯例：投入资金为负，收回/期末资产市值为正
 * @param cashflows   现金流数组（需包含至少 1 笔正现金流与 1 笔负现金流）
 * @param n           现金流数量
 * @param out_xirr_pct 输出年化百分比（如 12.5 表示 12.5%）
 * @param out_valid    输出是否成功收敛且满足计算前提
 * @return 0 成功，-1 参数非法
 */
int mf_analytics_calc_xirr(const mf_analytics_cashflow_t* cashflows,
                           size_t                         n,
                           double*                        out_xirr_pct,
                           bool*                          out_valid);

/**
 * @brief 将基准指数日线按组合日期网格前向填充对齐并计算超额收益
 * @param nav_points   组合 TWRR 输出点（提供对齐日期网格与 cumulative_pct）
 * @param n_nav        组合点数
 * @param bars         基准指数升序历史行情
 * @param n_bars       指数点数
 * @param out_points   长度 >= n_nav 的对齐输出数组
 * @param out_bench_cum_pct   基准期末累计收益（%）
 * @param out_excess_pct      超额收益 = 组合累计收益 - 基准累计收益（%）
 * @param out_has_data        是否存在可用基准点
 * @return 0 成功，-1 参数非法
 */
int mf_analytics_align_benchmark(const mf_analytics_nav_point_t*     nav_points,
                                 size_t                              n_nav,
                                 const mf_analytics_benchmark_bar_t* bars,
                                 size_t                              n_bars,
                                 mf_analytics_benchmark_point_t*     out_points,
                                 double*                             out_bench_cum_pct,
                                 double*                             out_excess_pct,
                                 bool*                               out_has_data);

#ifdef __cplusplus
}
#endif

#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 目标资产配置保存条目
 */
typedef struct mf_target_allocation_entry {
    char   bucket_key[64];
    double target_weight_pct; /**< 目标百分比 0.0..100.0 */
} mf_target_allocation_entry_t;

/**
 * @brief 单个配置维度的再平衡计算输入
 */
typedef struct mf_rebalance_bucket_input {
    char   bucket_key[64];
    double current_value;     /**< 当前市值（基准货币） */
    double target_weight_pct; /**< 目标百分比 0.0..100.0 */
    int    asset_count;
} mf_rebalance_bucket_input_t;

/**
 * @brief 单个配置维度的再平衡计算结果
 */
typedef struct mf_rebalance_bucket_result {
    char   bucket_key[64];
    char   label[64];
    double current_value;
    double current_weight_pct;
    double target_weight_pct;
    double drift_pct;       /**< current_weight_pct - target_weight_pct */
    double target_value;    /**< projected_total * target_weight_pct / 100 */
    double delta_amount;    /**< target_value - current_value（正=买入，负=卖出） */
    char   action[16];      /**< "buy" | "sell" | "hold" */
    bool   needs_rebalance;
    int    asset_count;
} mf_rebalance_bucket_result_t;

/**
 * @brief 组合再平衡汇总指标
 */
typedef struct mf_rebalance_summary {
    double total_value;
    double projected_total_value;
    double additional_cash;
    double drift_threshold_pct;
    double target_weight_sum_pct;
    double max_abs_drift_pct;
    double total_buy_amount;
    double total_sell_amount;
    double turnover_amount;
    int    needs_rebalance_count;
    bool   has_targets;
} mf_rebalance_summary_t;

/**
 * @brief 校验资产配置维度是否合法 ("asset_class", "currency", "market")
 */
bool mf_rebalance_is_valid_dimension(const char* dimension);

/**
 * @brief 将资产子类型归一化为标准资产类别桶键
 */
void mf_rebalance_classify_asset_class(const char* asset_type, char* out_key, size_t out_sz);

/**
 * @brief 按标的代码、子类型及币种识别所属市场区域桶键
 */
void mf_rebalance_classify_market(const char* symbol,
                                  const char* asset_type,
                                  const char* currency,
                                  char*       out_key,
                                  size_t      out_sz);

/**
 * @brief 返回维度桶键的展示名称
 */
const char* mf_rebalance_bucket_label(const char* dimension, const char* bucket_key);

/**
 * @brief 计算各配置维度的当前权重、偏离度及调仓买卖金额
 */
int mf_rebalance_compute(const char*                        dimension,
                         const mf_rebalance_bucket_input_t* inputs,
                         size_t                             n_inputs,
                         double                             additional_cash,
                         double                             drift_threshold_pct,
                         mf_rebalance_bucket_result_t*      out_results,
                         mf_rebalance_summary_t*            out_summary);

#ifdef __cplusplus
}
#endif

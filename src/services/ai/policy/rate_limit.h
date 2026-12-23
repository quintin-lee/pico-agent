#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file rate_limit.h
 * @brief 用户级"每分钟调用频次"限频 LRU 组件 —— 消除 policy.c（全局 AI 策略）
 *        与 mcp_bridge.c（MCP 专属限频）各自复制一份的重复实现。
 *
 * 组件本身是纯机制：滑动分钟窗口 + 每用户计数 + 环形 LRU 淘汰，
 * 不携带任何策略语义。两个消费方各自持有独立实例（独立状态、独立锁），
 * 职责边界如下，切勿合并为同一实例：
 *
 *  - ai_policy 全局频次上限（policy.c）：覆盖所有 AI 工具调用，
 *    上限来自 ai_policy_rules_t.max_frequency_per_minute（默认 60/分）。
 *    loop 外层评估计数（count=true）；dispatcher / mcp_bridge 的二道门
 *    评估只读（count=false），不重复计数。
 *  - MCP 专属限频（mcp_bridge.c）：仅拦截 "mcp:<id>:<tool>" 远端调用，
 *    上限来自 PICO_AGENT_MCP_RATE_PER_MIN（默认 30/分），超限返回结构化
 *    mcp_rate_limited（设计 §5 / §9）。
 *
 * 两个实例共享同一组件语义，但计数互相独立：MCP 调用同时受全局上限与
 * MCP 专属上限双重约束。
 */

#define AI_RATE_LIMIT_MAX_USERS 256 /**< LRU 实例最大追踪用户数（满表淘汰最旧条目） */

typedef struct ai_rate_limit_s ai_rate_limit_t;

/**
 * @brief 构造一个限频实例（容量恒为 AI_RATE_LIMIT_MAX_USERS）。
 * @return 堆分配实例；调用方通过 ai_rate_limit_free 释放。
 */
ai_rate_limit_t* ai_rate_limit_new(void);

/**
 * @brief 释放限频实例。
 */
void ai_rate_limit_free(ai_rate_limit_t* rl);

/**
 * @brief 检查用户当前分钟窗口是否允许调用；允许时可选地计数。
 *
 * @param rl           限频实例
 * @param user_id      用户 ID（<= 0 直接放行且不计数）
 * @param limit_per_min 每分钟上限（<= 0 表示禁用该限频，直接放行且不计数）
 * @param count        true 时通过即计数一次；false 时只检查不计数（二道门）
 * @return true 放行；false 触发限流
 */
bool ai_rate_limit_check(ai_rate_limit_t* rl,
                         int64_t          user_id,
                         int              limit_per_min,
                         bool             count);

/**
 * @brief 清空实例的全部计数（主要供单元测试使用）。
 */
void ai_rate_limit_reset(ai_rate_limit_t* rl);

#ifdef __cplusplus
}
#endif
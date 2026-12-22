/**
 * @file tool_router.h
 * @brief 基于意图的动态 AI Tool 路由与子集裁剪
 */
#pragma once

#include "csilk/drivers/ai.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AI_TOOL_GROUP_CORE       (1u << 0)
#define AI_TOOL_GROUP_EXPENSE    (1u << 1)
#define AI_TOOL_GROUP_ASSET_TX   (1u << 2)
#define AI_TOOL_GROUP_TRANSFER   (1u << 3)
#define AI_TOOL_GROUP_BUDGET     (1u << 4)
#define AI_TOOL_GROUP_DCA        (1u << 5)
#define AI_TOOL_GROUP_CASHFLOW   (1u << 6)
#define AI_TOOL_GROUP_GOAL       (1u << 7)
#define AI_TOOL_GROUP_CALC       (1u << 8)
#define AI_TOOL_GROUP_WEB_NEWS   (1u << 9)
#define AI_TOOL_GROUP_META_WRITE (1u << 10)
#define AI_TOOL_GROUP_ALL        0xFFFFFFFFu

/**
 * @brief 检查环境变量是否启用了动态工具路由（默认启用，MINEFOLIO_AI_TOOL_ROUTING=0/false/off 关闭）
 */
bool ai_tool_router_is_enabled(void);

/**
 * @brief 根据用户输入与非持久化运行时页面上下文计算目标工具分组位掩码
 *
 * 内置编译期默认规则始终兜底；进程首次调用本函数时会惰性加载 JSON 规则文件
 * （路径：MINEFOLIO_AI_TOOL_ROUTING_KEYWORDS / AI_TOOL_ROUTING_KEYWORDS 环境变量，
 * 缺省 config/ai_tool_routing.json；文件缺失或无效时保持内置默认规则）。
 */
uint32_t ai_tool_router_classify_intent(const char* user_prompt, const char* runtime_context);

/**
 * @brief 注入数据驱动的意图规则 JSON（覆盖文件配置；解析失败不改变当前规则集）
 *
 * JSON schema（示例见 backend/config/ai_tool_routing.sample.json）:
 *   { "replace_defaults": false, "rules": [
 *       { "group": "asset_tx" | ["calc", "asset_tx"] | 32, "keywords": ["加密", "tax"] } ] }
 * group 支持分组名（core/expense/asset_tx/transfer/budget/dca/cashflow/goal/calc/
 * web_news/meta_write，"all" 表示全量 AI_TOOL_GROUP_ALL）、数字位掩码值或混合数组。
 * replace_defaults=true 时仅使用注入规则（空规则集将使路由回退全量）。
 *
 * @param[in] json JSON 字符串（关键词会在内部复制，调用方保留原指针所有权）
 * @return 0 成功；-1 解析失败（保持原规则集）
 */
int ai_tool_router_apply_rules_json(const char* json);

/**
 * @brief 从文件加载规则 JSON；path 为 NULL 或空时解析默认路径
 *        （MINEFOLIO_AI_TOOL_ROUTING_KEYWORDS / AI_TOOL_ROUTING_KEYWORDS 环境变量，
 *        缺省 config/ai_tool_routing.json）
 * @return 0 成功；-1 文件不存在/不可读/解析失败（不改变当前规则集）
 */
int ai_tool_router_load_rules_file(const char* path);

/**
 * @brief 清除已注入/加载的规则，恢复内置默认规则（供测试与运行时重载使用；
 *        之后首次路由会重新触发惰性文件加载）
 */
void ai_tool_router_reset_rules(void);

/**
 * @brief 按意图从全量工具列表中筛选浅拷贝子集（自动保留 CORE、mcp:* 及未映射工具）
 *
 * @return 新分配的 csilk_ai_tool_t 数组（调用方仅需 free() 返回指针，不得释放内部字段），
 *         或 NULL（当禁用、回退全量 AI_TOOL_GROUP_ALL、或筛选数量与全量一致时）。
 */
csilk_ai_tool_t* ai_tool_router_select(const csilk_ai_tool_t* all_tools,
                                       size_t                 all_count,
                                       const char*            user_prompt,
                                       const char*            runtime_context,
                                       size_t*                out_count);

#ifdef __cplusplus
}
#endif

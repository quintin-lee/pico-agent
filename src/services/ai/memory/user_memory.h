/**
 * @file user_memory.h
 * @brief 长期个人财务记忆净化、键名规范化与混合检索引擎
 */
#pragma once
#include "common/pool_fwd.h"

#include "csilk/csilk.h"
#include "services/ai/tools/mask.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 校验记忆类型（profile / preference / rule / fact）
 */
bool ai_user_memory_validate_kind(const char* kind);

/**
 * @brief 规范化记忆键名（raw_key 为空或非 ASCII 时根据标题生成确定性 mem_<hash>）
 */
void ai_user_memory_normalize_key(const char* raw_key,
                                  const char* fallback_title,
                                  char*       out,
                                  size_t      out_sz);

/**
 * @brief 对记忆文本进行提示注入清洗（移除控制字符、压缩空白并转义标记围栏）
 */
void ai_user_memory_sanitize_text(const char* in, char* out, size_t out_sz);

/**
 * @brief 加载并格式化用户长期财务记忆，注入到受控运行时上下文中
 * @return 写入字节数（不含结尾 NUL）；无启用记忆或出错返回 0
 */
size_t ai_user_memory_format_prompt(
    csilk_db_pool_t* pool, int64_t user_id, int64_t ledger_id, char* out_buf, size_t out_sz);

/**
 * @brief 基于当前查询词相关性排序（置顶保底 + 规则/画像/账本权重 + 关键词重合）并截取 Top-K 长期记忆
 */
size_t ai_user_memory_format_prompt_for_query(csilk_db_pool_t*       pool,
                                              int64_t     user_id,
                                              int64_t     ledger_id,
                                              const char* query,
                                              size_t      max_items,
                                              char*       out_buf,
                                              size_t      out_sz);

/**
 * @brief 完整混合检索入口（置顶保底 + 停用词/领域意图扩展 + Qdrant RRF 融合 + 隐私脱敏 + 命中统计）
 * @param out_injected_items 可选输出注入项元数据数组（调用方 csilk_json_free）
 */
size_t ai_user_memory_retrieve_prompt(csilk_db_pool_t*             pool,
                                      int64_t           user_id,
                                      int64_t           ledger_id,
                                      const char*       query,
                                      const char*       page_context_hint,
                                      ai_privacy_mode_t privacy_mode,
                                      size_t            max_items,
                                      char*             out_buf,
                                      size_t            out_sz,
                                      csilk_json_t**    out_injected_items);

/**
 * @brief 结合近期历史用户消息构建多轮记忆检索查询（补全短句/指代上下文）
 */
void ai_user_memory_build_multiturn_query(const csilk_json_t* history,
                                          const char*         current_query,
                                          char*               out,
                                          size_t              out_sz);

#ifdef __cplusplus
}
#endif

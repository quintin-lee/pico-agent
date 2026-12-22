/**
 * @file memory_distill.h
 * @brief 后台候选长期记忆异步提炼引擎（单连接 SQLite 线程安全：worker 只调 LLM，主线程串行落库为 candidate）
 */
#pragma once
#include "common/pool_fwd.h"

#include "csilk/csilk.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MF_AI_MEMORY_MAX_CANDIDATES_PER_USER 20

void ai_memory_distill_pool_init(void);
void ai_memory_distill_pool_shutdown(void);

/**
 * @brief 主线程：将后台已提炼完成的候选记忆串行落库为 status='candidate'
 */
void ai_memory_distill_flush_pending(csilk_db_pool_t* pool);

/**
 * @brief 解析 LLM 返回的候选记忆 JSON 数组（支持 markdown fenced JSON），最多返回 3 条有效结构化对象
 * @return 调用方负责 csilk_json_free；无有效条目返回 NULL
 */
csilk_json_t* ai_memory_distill_parse_response(const char* raw_text);

/**
 * @brief 主线程：快照会话近期消息与已有记忆，异步入队后台提炼候选长期记忆
 * @return 0 已入队或跳过，-1 参数非法/队列满
 */
int ai_memory_distill_enqueue_session(csilk_db_pool_t* pool, int64_t user_id, int64_t session_id, int64_t ledger_id);

/**
 * @brief 对话完成后的轻量自动提炼触发器（消息数/间隔节流 + 偏好信号词检测）
 */
void ai_memory_distill_maybe_trigger(csilk_db_pool_t* pool, int64_t user_id, int64_t session_id, int64_t ledger_id);

/**
 * @brief 重置自动提炼节流状态（仅供单元测试使用）
 */
void ai_memory_distill_reset_throttle(void);

/**
 * @brief 暂存一组解析后的候选记忆供 flush 测试使用（仅供单元测试使用；接管 items 所有权）
 */
void ai_memory_distill_stage_test_items(int64_t       user_id,
                                        int64_t       session_id,
                                        int64_t       ledger_id,
                                        csilk_json_t* items);

#ifdef __cplusplus
}
#endif

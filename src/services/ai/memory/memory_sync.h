/**
 * @file memory_sync.h
 * @brief AI 记忆向量同步异步 Outbox 协调器（单连接 SQLite 线程安全：worker 只做 HTTP，主线程串行触库）
 */
#pragma once
#include "common/pool_fwd.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化向量同步后台工作线程（在 ai_init 中调用）
 */
void ai_memory_sync_init(void);

/**
 * @brief 停止并清理向量同步后台工作线程（在 ai_shutdown 中调用）
 */
void ai_memory_sync_shutdown(void);

/**
 * @brief 主线程：把 worker 暂存的完成/失败结果串行写回数据库 Outbox 与记忆元数据
 */
void ai_memory_sync_flush_completions(csilk_db_pool_t* pool);

/**
 * @brief 主线程：刷新上次完成项，拉取待同步 Outbox 并快照配置派发后台同步
 */
void ai_memory_sync_kick(csilk_db_pool_t* pool);

/**
 * @brief 主线程：同步处理一轮待处理 Outbox（主要用于单元测试与显式重建）
 * @return 成功处理的条数（出错返回 -1）
 */
int ai_memory_sync_process_pending_sync(csilk_db_pool_t* pool);

/**
 * @brief 周期维护：归档已过期记忆并触发 Outbox 同步（主线程/调度线程调用）
 */
int ai_memory_sync_maintenance(csilk_db_pool_t* pool);

/**
 * @brief 用户被级联删除后，清理其外部向量库中的残留点（尽力而为，不阻断删除）
 */
void ai_memory_sync_on_user_purged(int64_t user_id);

#ifdef __cplusplus
}
#endif

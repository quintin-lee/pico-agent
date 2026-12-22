/**
 * @file ai_memory_repo_impl.h
 * @brief AI 长期个人财务记忆与向量同步 Outbox 仓储接口
 */
#pragma once
#include "common/pool_fwd.h"

#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 列出用户记忆条目（按 pinned DESC, updated_at DESC, id DESC 排序）
 * @param ledger_id >0 时同时返回全局 (0) 与该账本记忆；<=0 时返回全部
 */
csilk_json_t* mf_ai_memory_repo_list(
    csilk_db_pool_t* pool, int64_t user_id, int64_t ledger_id, bool include_disabled, const char* kind_filter);

/**
 * @brief 扩展列出用户记忆条目（支持状态、来源、过期过滤）
 */
csilk_json_t* mf_ai_memory_repo_list_ex(csilk_db_pool_t*       pool,
                                        int64_t     user_id,
                                        int64_t     ledger_id,
                                        bool        include_disabled,
                                        bool        include_expired,
                                        const char* kind_filter,
                                        const char* status_filter,
                                        const char* source_filter);

/**
 * @brief 按 ID 查询单条记忆（校验 user_id 归属）
 */
csilk_json_t* mf_ai_memory_repo_get(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/**
 * @brief 按 (user_id, ledger_id, memory_key) 查询单条记忆
 */
csilk_json_t* mf_ai_memory_repo_find_by_key(csilk_db_pool_t*       pool,
                                            int64_t     user_id,
                                            int64_t     ledger_id,
                                            const char* memory_key);

/**
 * @brief 创建或按 (user_id, ledger_id, memory_key) 幂等覆盖更新记忆
 */
int mf_ai_memory_repo_upsert(csilk_db_pool_t*       pool,
                             int64_t     user_id,
                             int64_t     ledger_id,
                             const char* kind,
                             const char* memory_key,
                             const char* title,
                             const char* content,
                             const char* source,
                             int         pinned,
                             int         enabled,
                             int64_t*    out_id);

/**
 * @brief 扩展 Upsert（支持生命周期字段及 pinned < 0 时在冲突更新时保留原值）
 */
int mf_ai_memory_repo_upsert_ex(csilk_db_pool_t*       pool,
                                int64_t     user_id,
                                int64_t     ledger_id,
                                const char* kind,
                                const char* memory_key,
                                const char* title,
                                const char* content,
                                const char* source,
                                int         pinned,
                                int         enabled,
                                const char* status,
                                int         locked,
                                const char* expires_at,
                                int64_t     source_session_id,
                                int64_t*    out_id);

/**
 * @brief 按 ID 部分或全量更新已有记忆（NULL 参数保持原值，pinned/enabled < 0 保持原值）
 */
int mf_ai_memory_repo_update(csilk_db_pool_t*       pool,
                             int64_t     user_id,
                             int64_t     id,
                             const char* kind,
                             const char* title,
                             const char* content,
                             int         pinned,
                             int         enabled);

/**
 * @brief 扩展更新已有记忆（支持账本作用域、锁定、状态、过期时间）
 */
int mf_ai_memory_repo_update_ex(csilk_db_pool_t*       pool,
                                int64_t     user_id,
                                int64_t     id,
                                int64_t     ledger_id,
                                const char* kind,
                                const char* title,
                                const char* content,
                                int         pinned,
                                int         enabled,
                                int         locked,
                                const char* status,
                                const char* expires_at,
                                bool        clear_expires_at);

/**
 * @brief 按 ID 删除记忆
 */
int mf_ai_memory_repo_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/**
 * @brief 按 (user_id, ledger_id, memory_key) 删除记忆
 */
int mf_ai_memory_repo_delete_by_key(csilk_db_pool_t*       pool,
                                    int64_t     user_id,
                                    int64_t     ledger_id,
                                    const char* memory_key,
                                    int64_t*    out_deleted_id);

/**
 * @brief 统计用户未归档记忆总条数
 */
int64_t mf_ai_memory_repo_count(csilk_db_pool_t* pool, int64_t user_id);

/**
 * @brief 批量累加注入命中次数与最近命中时间
 */
int mf_ai_memory_repo_record_hits(csilk_db_pool_t* pool, int64_t user_id, const int64_t* ids, size_t count);

/**
 * @brief 更新记忆条目的最近向量化模型与维度
 */
int mf_ai_memory_repo_mark_embedded(csilk_db_pool_t* pool, int64_t memory_id, const char* model, int dim);

/**
 * @brief 查询用户记忆向量索引统计（总启用数、已向量化数、待同步 Outbox 数）
 */
int mf_ai_memory_repo_vector_stats(csilk_db_pool_t*    pool,
                                   int64_t  user_id,
                                   int64_t* out_active,
                                   int64_t* out_indexed,
                                   int64_t* out_pending_outbox);

int mf_ai_memory_repo_vector_stats_ex(csilk_db_pool_t*    pool,
                                      int64_t  user_id,
                                      int64_t* out_active,
                                      int64_t* out_indexed,
                                      int64_t* out_pending_outbox,
                                      int64_t* out_failed_outbox);

int mf_ai_memory_repo_last_embedded_dim(csilk_db_pool_t* pool, int64_t user_id);

int mf_ai_memory_repo_archive_expired(
    csilk_db_pool_t* pool, int64_t* out_user_ids, int64_t* out_mem_ids, size_t max_rows, size_t* out_cnt);

int mf_ai_memory_repo_archive_expired_for_user(
    csilk_db_pool_t* pool, int64_t user_id, int64_t* out_mem_ids, size_t max_rows, size_t* out_cnt);

/**
 * @brief 统计用户各生命周期状态（active / candidate / archived）的记忆条数
 */
int mf_ai_memory_repo_status_counts(csilk_db_pool_t*    pool,
                                    int64_t  user_id,
                                    int64_t  ledger_id,
                                    int64_t* out_active,
                                    int64_t* out_candidate,
                                    int64_t* out_archived);

/**
 * @brief 更新记忆条目的关联业务实体及失效原因标记
 */
int mf_ai_memory_repo_update_link_stale(csilk_db_pool_t*       pool,
                                        int64_t     user_id,
                                        int64_t     id,
                                        bool        update_link,
                                        const char* entity_type,
                                        int64_t     entity_id,
                                        bool        update_stale,
                                        const char* stale_reason);

/**
 * @brief 写入一条向量同步 Outbox 任务（op: upsert / delete / purge_user）
 */
int mf_ai_memory_outbox_enqueue(
    csilk_db_pool_t* pool, int64_t user_id, int64_t memory_id, const char* op, const char* payload_json);

/**
 * @brief 拉取待处理的 Outbox 任务（attempts < 5）
 */
csilk_json_t* mf_ai_memory_outbox_fetch_pending(csilk_db_pool_t* pool, int limit);

/**
 * @brief 删除已成功处理的 Outbox 任务
 */
int mf_ai_memory_outbox_delete(csilk_db_pool_t* pool, int64_t outbox_id);

/**
 * @brief 记录 Outbox 失败次数与错误信息
 */
int mf_ai_memory_outbox_mark_failed(csilk_db_pool_t* pool, int64_t outbox_id, const char* err_msg);

/**
 * @brief 将用户全部 active 启用记忆重新入队同步向量索引
 */
int mf_ai_memory_outbox_enqueue_reindex_user(csilk_db_pool_t* pool, int64_t user_id);

int mf_ai_memory_outbox_retry_failed(csilk_db_pool_t* pool, int64_t user_id);

int64_t mf_ai_memory_repo_count_stale_model(csilk_db_pool_t* pool, int64_t user_id, const char* current_model);

int mf_ai_memory_repo_clear_embedded_all(csilk_db_pool_t* pool);

csilk_json_t* mf_ai_memory_repo_list_users_with_links(csilk_db_pool_t* pool, int limit);

/**
 * @brief 将记忆归档并记录归档原因与合并目标 ID
 */
int mf_ai_memory_repo_archive_with_meta(
    csilk_db_pool_t* pool, int64_t user_id, int64_t id, const char* archive_reason, int64_t merged_into_id);

/**
 * @brief 清空归档原因与合并目标 ID（恢复激活时调用）
 */
int mf_ai_memory_repo_clear_archive_meta(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/**
 * @brief 累加记忆命中次数（合并从条目热度到主条目时调用）
 */
int mf_ai_memory_repo_add_hits(csilk_db_pool_t* pool, int64_t user_id, int64_t id, int64_t delta_hits);

/**
 * @brief 列出存在 active 或 candidate 记忆的用户 ID 列表（供周期衰减与合并巡检）
 */
csilk_json_t* mf_ai_memory_repo_list_consolidation_users(csilk_db_pool_t* pool, int limit);
csilk_json_t* mf_ai_memory_repo_list_consolidation_users_after(csilk_db_pool_t*   pool,
                                                                 int64_t after_user_id,
                                                                 int     limit);

#ifdef __cplusplus
}
#endif

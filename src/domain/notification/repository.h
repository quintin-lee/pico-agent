#pragma once
#include "common/pool_fwd.h"

#include "domain/notification/entity.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 写入一条站内消息
 * @return 0 新建成功，1 命中 dedup_key 幂等跳过，-1 参数或数据库失败
 */
int mf_notification_repo_create(csilk_db_pool_t* pool, const mf_notification_t* n, int64_t* out_id);

/**
 * @brief 分页查询用户消息列表（返回带 ledger_name 的 JSON 数组，调用方负责释放）
 *
 * 账本作用域约定：
 * - ledger_id > 0：匹配 `(ledger_id = ? OR ledger_id = 0)`，确保跨账本全局消息（ledger_id = 0）
 *   在任意显式账本筛选下依然可见。
 * - ledger_id <= 0：包含该用户有权限查看的全部账本及全局消息。
 */
void* mf_notification_repo_list_paged(csilk_db_pool_t*       pool,
                                      int64_t     user_id,
                                      int64_t     ledger_id,
                                      const char* category,
                                      bool        unread_only,
                                      int64_t     page,
                                      int64_t     page_size,
                                      int64_t*    out_total);

/**
 * @brief 统计用户未读消息数（ledger_id > 0 时含 ledger_id = 0 全局消息；<= 0 时统计全账本）
 */
int64_t mf_notification_repo_unread_count(csilk_db_pool_t* pool, int64_t user_id, int64_t ledger_id);

/** @return 0 成功，1 不存在或非本人消息，-1 错误 */
int mf_notification_repo_mark_read(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/**
 * @brief 批量标记已读（ledger_id > 0 时匹配指定账本及 ledger_id = 0 全局消息；<= 0 时覆盖全账本）
 */
int mf_notification_repo_mark_all_read(
    csilk_db_pool_t* pool, int64_t user_id, int64_t ledger_id, const char* category, int64_t* out_affected);

/** @return 0 成功，1 不存在或非本人消息，-1 错误 */
int mf_notification_repo_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/**
 * @brief 批量清理已读消息（ledger_id > 0 时匹配指定账本及 ledger_id = 0 全局消息；<= 0 时覆盖全账本）
 */
int mf_notification_repo_delete_read(
    csilk_db_pool_t* pool, int64_t user_id, int64_t ledger_id, const char* category, int64_t* out_affected);

int mf_notification_repo_purge_expired(csilk_db_pool_t* pool, int read_days, int unread_days);

void* mf_notification_repo_list_admin_ids(csilk_db_pool_t* pool);

#ifdef __cplusplus
}
#endif

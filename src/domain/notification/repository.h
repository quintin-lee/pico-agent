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
 * @brief 分页查询用户消息列表（返回 JSON 数组，调用方负责释放）
 */
void* mf_notification_repo_list_paged(csilk_db_pool_t* pool,
                                      int64_t          user_id,
                                      const char*      category,
                                      bool             unread_only,
                                      int64_t          page,
                                      int64_t          page_size,
                                      int64_t*         out_total);

/** @brief 统计用户未读消息数 */
int64_t mf_notification_repo_unread_count(csilk_db_pool_t* pool, int64_t user_id);

/** @return 0 成功，1 不存在或非本人消息，-1 错误 */
int mf_notification_repo_mark_read(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/** @brief 批量标记已读 */
int mf_notification_repo_mark_all_read(
    csilk_db_pool_t* pool, int64_t user_id, const char* category, int64_t* out_affected);

/** @return 0 成功，1 不存在或非本人消息，-1 错误 */
int mf_notification_repo_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/** @brief 批量清理已读消息 */
int mf_notification_repo_delete_read(
    csilk_db_pool_t* pool, int64_t user_id, const char* category, int64_t* out_affected);

int mf_notification_repo_purge_expired(csilk_db_pool_t* pool, int read_days, int unread_days);

void* mf_notification_repo_list_admin_ids(csilk_db_pool_t* pool);

#ifdef __cplusplus
}
#endif

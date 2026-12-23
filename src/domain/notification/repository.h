#pragma once
#include "common/pool_fwd.h"

#include "domain/notification/entity.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Write an in-app message
 * @return 0 created, 1 idempotently skipped due to dedup_key hit, -1 parameter or database error
 */
int mf_notification_repo_create(csilk_db_pool_t* pool, const mf_notification_t* n, int64_t* out_id);

/**
 * @brief Paginated query of a user's messages (returns a JSON array; caller must free)
 */
void* mf_notification_repo_list_paged(csilk_db_pool_t* pool,
                                      int64_t          user_id,
                                      const char*      category,
                                      bool             unread_only,
                                      int64_t          page,
                                      int64_t          page_size,
                                      int64_t*         out_total);

/** @brief Count a user's unread messages */
int64_t mf_notification_repo_unread_count(csilk_db_pool_t* pool, int64_t user_id);

/** @return 0 success, 1 not found or not the user's message, -1 error */
int mf_notification_repo_mark_read(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/** @brief Batch mark as read */
int mf_notification_repo_mark_all_read(
    csilk_db_pool_t* pool, int64_t user_id, const char* category, int64_t* out_affected);

/** @return 0 success, 1 not found or not the user's message, -1 error */
int mf_notification_repo_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/** @brief Batch delete read messages */
int mf_notification_repo_delete_read(
    csilk_db_pool_t* pool, int64_t user_id, const char* category, int64_t* out_affected);

int mf_notification_repo_purge_expired(csilk_db_pool_t* pool, int read_days, int unread_days);

void* mf_notification_repo_list_admin_ids(csilk_db_pool_t* pool);

#ifdef __cplusplus
}
#endif

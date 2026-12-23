#pragma once
#include "common/pool_fwd.h"

#include "application/notification/commands.h"
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Emit a single in-app notification (with automatic validation and UTF-8-safe truncation)
 * @return 0 created, 1 idempotently skipped due to dedup_key hit, -1 error
 */
int notification_usecase_emit(csilk_db_pool_t* pool, const notification_emit_cmd_t* cmd, int64_t* out_id);

/**
 * @brief Emit a system-level in-app notification to all active administrator users
 */
int notification_usecase_emit_admins(csilk_db_pool_t* pool, const notification_emit_cmd_t* cmd);

csilk_json_t* notification_usecase_format_row(const csilk_json_t* row);

int notification_usecase_list(csilk_db_pool_t*          pool,
                              int64_t                   user_id,
                              const char*               category,
                              bool                      unread_only,
                              int64_t                   page,
                              int64_t                   page_size,
                              csilk_json_t**            out_resp);

int64_t notification_usecase_unread_count(csilk_db_pool_t* pool, int64_t user_id);

int notification_usecase_mark_read(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

int notification_usecase_mark_all_read(
    csilk_db_pool_t* pool, int64_t user_id, const char* category, int64_t* out_affected);

int notification_usecase_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

int notification_usecase_clear_read(
    csilk_db_pool_t* pool, int64_t user_id, const char* category, int64_t* out_affected);

int notification_usecase_purge_expired(csilk_db_pool_t* pool, int read_days, int unread_days);

#ifdef __cplusplus
}
#endif

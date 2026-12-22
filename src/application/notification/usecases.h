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
 * @brief 发射单条站内消息（自动校验与 UTF-8 安全截断）
 * @return 0 新建成功，1 命中 dedup_key 幂等跳过，-1 错误
 */
int notification_usecase_emit(csilk_db_pool_t* pool, const notification_emit_cmd_t* cmd, int64_t* out_id);

/**
 * @brief 向所有活跃管理员用户发射系统级站内消息
 */
int notification_usecase_emit_admins(csilk_db_pool_t* pool, const notification_emit_cmd_t* cmd);

csilk_json_t* notification_usecase_format_row(const csilk_json_t* row);

int notification_usecase_list(csilk_db_pool_t*          pool,
                              int64_t        user_id,
                              int64_t        ledger_id,
                              const char*    category,
                              bool           unread_only,
                              int64_t        page,
                              int64_t        page_size,
                              csilk_json_t** out_resp);

int64_t notification_usecase_unread_count(csilk_db_pool_t* pool, int64_t user_id, int64_t ledger_id);

int notification_usecase_mark_read(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

int notification_usecase_mark_all_read(
    csilk_db_pool_t* pool, int64_t user_id, int64_t ledger_id, const char* category, int64_t* out_affected);

int notification_usecase_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

int notification_usecase_clear_read(
    csilk_db_pool_t* pool, int64_t user_id, int64_t ledger_id, const char* category, int64_t* out_affected);

int notification_usecase_purge_expired(csilk_db_pool_t* pool, int read_days, int unread_days);

#ifdef __cplusplus
}
#endif

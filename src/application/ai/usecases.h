#pragma once
#include "common/pool_fwd.h"

#include "csilk/csilk.h"
#include "application/ai/commands.h"
#include "application/ai/dtos.h"

int ai_usecase_models_list(csilk_json_t** out_data, ai_usecase_result_t* out_res);

int ai_usecase_sessions_list(csilk_db_pool_t*                pool,
                             int64_t              user_id,
                             int64_t              page,
                             int64_t              page_size,
                             csilk_json_t**       out_data,
                             int64_t*             out_total,
                             ai_usecase_result_t* out_res);

/**
 * @brief Incremental sync: list sessions with updated_at later than since_ts
 */
int ai_usecase_sessions_sync(csilk_db_pool_t*       pool,
                             int64_t                user_id,
                             int64_t                since_ts,
                             csilk_json_t**         out_data,
                             ai_usecase_result_t*   out_res);

/**
 * @brief Incremental sync: list messages in a session with id greater than after_id
 */
int ai_usecase_messages_sync(csilk_db_pool_t*       pool,
                             int64_t                user_id,
                             int64_t                session_id,
                             int64_t                after_id,
                             csilk_json_t**         out_data,
                             ai_usecase_result_t*   out_res);

int ai_usecase_sessions_create(csilk_db_pool_t*                          pool,
                               const ai_create_session_cmd_t* cmd,
                               int64_t*                       out_id,
                               ai_usecase_result_t*           out_res);

int ai_usecase_sessions_get(
    csilk_db_pool_t* pool, int64_t user_id, int64_t id, csilk_json_t** out_data, ai_usecase_result_t* out_res);

int ai_usecase_sessions_update(csilk_db_pool_t*                          pool,
                               const ai_update_session_cmd_t* cmd,
                               ai_usecase_result_t*           out_res);

int
ai_usecase_sessions_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id, ai_usecase_result_t* out_res);

int ai_usecase_messages_list(csilk_db_pool_t*                pool,
                             int64_t              user_id,
                             int64_t              session_id,
                             int64_t              page,
                             int64_t              page_size,
                             csilk_json_t**       out_data,
                             int64_t*             out_total,
                             ai_usecase_result_t* out_res);

int ai_usecase_settings_get(csilk_json_t** out_data, ai_usecase_result_t* out_res);

int ai_usecase_settings_update(csilk_db_pool_t* pool, const csilk_json_t* body, ai_usecase_result_t* out_res);

int ai_usecase_workflows_list(csilk_json_t** out_data, ai_usecase_result_t* out_res);

int ai_usecase_trace_list(csilk_db_pool_t*                pool,
                          int64_t              user_id,
                          int64_t              page,
                          int64_t              page_size,
                          const char*          provider,
                          const char*          model,
                          csilk_json_t**       out_data,
                          int64_t*             out_total,
                          ai_usecase_result_t* out_res);

int ai_usecase_trace_stats(csilk_db_pool_t*                pool,
                           int64_t              user_id,
                           csilk_json_t**       out_data,
                           ai_usecase_result_t* out_res);

int ai_usecase_trace_get(
    csilk_db_pool_t* pool, int64_t user_id, int64_t id, csilk_json_t** out_data, ai_usecase_result_t* out_res);

void ai_usecase_mark_action_executed(csilk_db_pool_t* pool, int64_t user_id, const char* draft_token);

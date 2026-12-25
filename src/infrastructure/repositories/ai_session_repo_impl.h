#pragma once

/**
 * @file ai_session_repo_impl.h
 * @brief Infrastructure-layer AI session repository implementation header
 */

#include "csilk/csilk.h"
#include <stdint.h>

csilk_json_t* mf_ai_session_list(
    csilk_db_pool_t* pool, int64_t user_id, int64_t page, int64_t page_size, int64_t* total);

csilk_json_t* mf_ai_session_get(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/**
 * @brief Incremental sync: list sessions with updated_at later than since_ts (unix seconds)
 */
csilk_json_t* mf_ai_session_list_since(
    csilk_db_pool_t* pool, int64_t user_id, int64_t since_ts, int limit);

int64_t mf_ai_session_find_by_title(csilk_db_pool_t* pool, int64_t user_id, const char* title);

int64_t mf_ai_session_insert(csilk_db_pool_t* pool,
                             int64_t          user_id,
                             const char*      title,
                             const char*      model,
                             const char*      provider);

int mf_ai_session_update(csilk_db_pool_t* pool,
                         int64_t          user_id,
                         int64_t          id,
                         const char*      title,
                         const char*      model,
                         const char*      provider);

int mf_ai_session_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

csilk_json_t* mf_ai_message_list(
    csilk_db_pool_t* pool, int64_t session_id, int64_t page, int64_t page_size, int64_t* total);

csilk_json_t* mf_ai_message_recent(csilk_db_pool_t* pool, int64_t session_id, int limit);

/**
 * @brief Incremental sync: list messages in a session with id greater than after_id (ascending id)
 */
csilk_json_t* mf_ai_message_list_after(
    csilk_db_pool_t* pool, int64_t session_id, int64_t after_id, int limit);

int64_t mf_ai_message_insert(csilk_db_pool_t* pool,
                             int64_t          session_id,
                             const char*      role,
                             const char*      content,
                             const char*      model,
                             const char*      thinking_content,
                             const char*      tool_calls_json);

int64_t mf_ai_message_insert_ex(csilk_db_pool_t* pool,
                                int64_t          session_id,
                                const char*      role,
                                const char*      content,
                                const char*      model,
                                const char*      thinking_content,
                                const char*      tool_calls_json,
                                const char*      memory_refs_json);

int mf_ai_message_delete_last_assistant(csilk_db_pool_t* pool, int64_t session_id);

/**
 * @brief Delete all messages in a session with id >= from_id (history truncation before edit & resend)
 * @param pool database connection pool
 * @param session_id session ID
 * @param from_id starting message ID (inclusive); passing a non-existent large ID is equivalent to no deletion
 * @return number of rows actually deleted; -1 on failure
 */
int mf_ai_messages_delete_from(csilk_db_pool_t* pool, int64_t session_id, int64_t from_id);

char* mf_ai_summary_get(csilk_db_pool_t* pool, int64_t session_id);

int mf_ai_summary_upsert(csilk_db_pool_t* pool,
                         int64_t          session_id,
                         int64_t          user_id,
                         const char*      summary_text,
                         int              token_count);

csilk_json_t* mf_ai_summary_list_recent(csilk_db_pool_t* pool,
                                        int64_t          user_id,
                                        int64_t          exclude_session_id,
                                        int              limit);

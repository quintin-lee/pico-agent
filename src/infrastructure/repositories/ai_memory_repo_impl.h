/**
 * @file ai_memory_repo_impl.h
 * @brief AI long-term memory and vector sync Outbox repository interface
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
 * @brief List a user's memory entries (ordered by pinned DESC, updated_at DESC, id DESC)
 */
csilk_json_t* mf_ai_memory_repo_list(
    csilk_db_pool_t* pool, int64_t user_id, bool include_disabled, const char* kind_filter);

/**
 * @brief Extended listing of a user's memory entries (supports status, source and expiry filters)
 */
csilk_json_t* mf_ai_memory_repo_list_ex(csilk_db_pool_t* pool,
                                        int64_t          user_id,
                                        bool             include_disabled,
                                        bool             include_expired,
                                        const char*      kind_filter,
                                        const char*      status_filter,
                                        const char*      source_filter);

/**
 * @brief Query a single memory by ID (validating user_id ownership)
 */
csilk_json_t* mf_ai_memory_repo_get(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/**
 * @brief Query a single memory by (user_id, memory_key)
 */
csilk_json_t* mf_ai_memory_repo_find_by_key(csilk_db_pool_t* pool,
                                            int64_t          user_id,
                                            const char*      memory_key);

/**
 * @brief Create or idempotently overwrite a memory by (user_id, memory_key)
 */
int mf_ai_memory_repo_upsert(csilk_db_pool_t* pool,
                             int64_t          user_id,
                             const char*      kind,
                             const char*      memory_key,
                             const char*      title,
                             const char*      content,
                             const char*      source,
                             int              pinned,
                             int              enabled,
                             int64_t*         out_id);

/**
 * @brief Extended upsert (supports lifecycle fields and preserving original value on conflict when pinned < 0)
 */
int mf_ai_memory_repo_upsert_ex(csilk_db_pool_t* pool,
                                int64_t          user_id,
                                const char*      kind,
                                const char*      memory_key,
                                const char*      title,
                                const char*      content,
                                const char*      source,
                                int              pinned,
                                int              enabled,
                                const char*      status,
                                int              locked,
                                const char*      expires_at,
                                int64_t          source_session_id,
                                int64_t*         out_id);

/**
 * @brief Partially or fully update an existing memory by ID (NULL params keep original values, pinned/enabled < 0 keeps original)
 */
int mf_ai_memory_repo_update(csilk_db_pool_t* pool,
                             int64_t          user_id,
                             int64_t          id,
                             const char*      kind,
                             const char*      title,
                             const char*      content,
                             int              pinned,
                             int              enabled);

/**
 * @brief Extended update of an existing memory (supports locking, status and expiry time)
 */
int mf_ai_memory_repo_update_ex(csilk_db_pool_t* pool,
                                int64_t          user_id,
                                int64_t          id,
                                const char*      kind,
                                const char*      title,
                                const char*      content,
                                int              pinned,
                                int              enabled,
                                int              locked,
                                const char*      status,
                                const char*      expires_at,
                                bool             clear_expires_at);

/**
 * @brief Delete a memory by ID
 */
int mf_ai_memory_repo_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/**
 * @brief Delete a memory by (user_id, memory_key)
 */
int mf_ai_memory_repo_delete_by_key(csilk_db_pool_t* pool,
                                    int64_t          user_id,
                                    const char*      memory_key,
                                    int64_t*         out_deleted_id);

/**
 * @brief Count a user's total unarchived memories
 */
int64_t mf_ai_memory_repo_count(csilk_db_pool_t* pool, int64_t user_id);

/**
 * @brief Batch-increment injection hit count and last hit timestamp
 */
int mf_ai_memory_repo_record_hits(csilk_db_pool_t* pool, int64_t user_id, const int64_t* ids, size_t count);

/**
 * @brief Update a memory entry's last vectorization model and dimension
 */
int mf_ai_memory_repo_mark_embedded(csilk_db_pool_t* pool, int64_t memory_id, const char* model, int dim);

/**
 * @brief Query vector index statistics for a user's memories (total enabled, vectorized, pending Outbox)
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
 * @brief Count a user's memories by lifecycle status (active / candidate / archived)
 */
int mf_ai_memory_repo_status_counts(csilk_db_pool_t*    pool,
                                    int64_t  user_id,
                                    int64_t* out_active,
                                    int64_t* out_candidate,
                                    int64_t* out_archived);

/**
 * @brief Update a memory entry's associated business entity and invalidation reason flag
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
 * @brief Enqueue a vector sync Outbox task (op: upsert / delete / purge_user)
 */
int mf_ai_memory_outbox_enqueue(
    csilk_db_pool_t* pool, int64_t user_id, int64_t memory_id, const char* op, const char* payload_json);

/**
 * @brief Fetch pending Outbox tasks (attempts < 5)
 */
csilk_json_t* mf_ai_memory_outbox_fetch_pending(csilk_db_pool_t* pool, int limit);

/**
 * @brief Delete successfully processed Outbox tasks
 */
int mf_ai_memory_outbox_delete(csilk_db_pool_t* pool, int64_t outbox_id);

/**
 * @brief Record an Outbox failure count and error info
 */
int mf_ai_memory_outbox_mark_failed(csilk_db_pool_t* pool, int64_t outbox_id, const char* err_msg);

/**
 * @brief Re-enqueue all of a user's active enabled memories for vector index sync
 */
int mf_ai_memory_outbox_enqueue_reindex_user(csilk_db_pool_t* pool, int64_t user_id);

int mf_ai_memory_outbox_retry_failed(csilk_db_pool_t* pool, int64_t user_id);

int64_t mf_ai_memory_repo_count_stale_model(csilk_db_pool_t* pool, int64_t user_id, const char* current_model);

int mf_ai_memory_repo_clear_embedded_all(csilk_db_pool_t* pool);

csilk_json_t* mf_ai_memory_repo_list_users_with_links(csilk_db_pool_t* pool, int limit);

/**
 * @brief Archive a memory and record the archive reason and merge target ID
 */
int mf_ai_memory_repo_archive_with_meta(
    csilk_db_pool_t* pool, int64_t user_id, int64_t id, const char* archive_reason, int64_t merged_into_id);

/**
 * @brief Clear archive reason and merge target ID (called when reactivating)
 */
int mf_ai_memory_repo_clear_archive_meta(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/**
 * @brief Increment a memory's hit count (called when merging heat from a duplicate into the primary entry)
 */
int mf_ai_memory_repo_add_hits(csilk_db_pool_t* pool, int64_t user_id, int64_t id, int64_t delta_hits);

/**
 * @brief List user IDs that have active or candidate memories (for periodic decay and merge sweeps)
 */
csilk_json_t* mf_ai_memory_repo_list_consolidation_users(csilk_db_pool_t* pool, int limit);
csilk_json_t* mf_ai_memory_repo_list_consolidation_users_after(csilk_db_pool_t*   pool,
                                                                 int64_t after_user_id,
                                                                 int     limit);

#ifdef __cplusplus
}
#endif

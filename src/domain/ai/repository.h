/**
 * @file repository.h
 * @brief AI domain repository contract interfaces (Domain AI Repository Interfaces)
 *
 * Dependency-rule enforcement point: the application layer (use cases) must only
 * include THIS header for AI session/message/summary and memory persistence —
 * never the infrastructure `ai_session_repo_impl.h` / `ai_memory_repo_impl.h`
 * headers directly. Infrastructure implementations satisfy these contracts;
 * swapping a backend means re-implementing the contracts, not touching use cases.
 *
 * Contract scope follows the project's "compact edition" convention:
 *  - generic session/message/summary and long-term-memory contracts live here;
 *  - one-off, host-specific business queries stay in infrastructure headers and
 *    are migrated here incrementally as callers move off the impl headers.
 *
 * NOTE: current contracts pass `csilk_db_pool_t*` + `csilk_json_t*` (the
 * project-wide persistence idiom). The JSON DTO shape is part of the contract
 * until entities mature; do not widen it silently.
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

/* -------------------------------------------------------------------------- */
/* Session / message repository contract (impl: ai_session_repo_impl.c)        */
/* -------------------------------------------------------------------------- */

csilk_json_t* mf_ai_session_list(
    csilk_db_pool_t* pool, int64_t user_id, int64_t page, int64_t page_size, int64_t* total);

csilk_json_t* mf_ai_session_get(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/** Incremental sync: sessions with updated_at later than since_ts (unix seconds) */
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

/** Incremental sync: messages with id greater than after_id (ascending id) */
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
 * Delete all messages with id >= from_id (history truncation before edit & resend).
 * @return number of rows deleted; -1 on failure.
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

/**
 * Mark the latest assistant message containing draft_token as executed.
 * @return 0 on success (no-op when not found); -1 on invalid parameters.
 */
int mf_ai_repo_mark_draft_executed(csilk_db_pool_t* pool, int64_t user_id, const char* draft_token);

/* -------------------------------------------------------------------------- */
/* Long-term memory repository contract (impl: ai_memory_repo_impl.c,          */
/* ai_memory_outbox_repo_impl.c)                                               */
/* -------------------------------------------------------------------------- */

/** List a user's memories (pinned DESC, updated_at DESC, id DESC) */
csilk_json_t* mf_ai_memory_repo_list(
    csilk_db_pool_t* pool, int64_t user_id, bool include_disabled, const char* kind_filter);

/** Extended listing (status / source / expiry filters) */
csilk_json_t* mf_ai_memory_repo_list_ex(csilk_db_pool_t* pool,
                                        int64_t          user_id,
                                        bool             include_disabled,
                                        bool             include_expired,
                                        const char*      kind_filter,
                                        const char*      status_filter,
                                        const char*      source_filter);

/** Query one memory by ID (validates user_id ownership) */
csilk_json_t* mf_ai_memory_repo_get(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/** Query one memory by (user_id, memory_key) */
csilk_json_t* mf_ai_memory_repo_find_by_key(csilk_db_pool_t* pool,
                                            int64_t          user_id,
                                            const char*      memory_key);

/** Create or idempotently overwrite a memory by (user_id, memory_key) */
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

/** Extended upsert (lifecycle fields; pinned < 0 preserves the original on conflict) */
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

/** Partial/full update by ID (NULL keeps original; pinned/enabled < 0 keeps original) */
int mf_ai_memory_repo_update(csilk_db_pool_t* pool,
                             int64_t          user_id,
                             int64_t          id,
                             const char*      kind,
                             const char*      title,
                             const char*      content,
                             int              pinned,
                             int              enabled);

/** Extended update (locking, status, expiry; clear_expires_at forces NULL) */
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

int mf_ai_memory_repo_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

int mf_ai_memory_repo_delete_by_key(csilk_db_pool_t* pool,
                                    int64_t          user_id,
                                    const char*      memory_key,
                                    int64_t*         out_deleted_id);

/** Count a user's total unarchived memories */
int64_t mf_ai_memory_repo_count(csilk_db_pool_t* pool, int64_t user_id);

/** Batch-increment injection hit counts and last-hit timestamps */
int mf_ai_memory_repo_record_hits(csilk_db_pool_t* pool, int64_t user_id, const int64_t* ids, size_t count);

/** Record a memory's last vectorization model and dimension */
int mf_ai_memory_repo_mark_embedded(csilk_db_pool_t* pool, int64_t memory_id, const char* model, int dim);

/** Vector index statistics (active / indexed / pending-outbox [/ failed-outbox]) */
int mf_ai_memory_repo_vector_stats(csilk_db_pool_t* pool,
                                   int64_t          user_id,
                                   int64_t*         out_active,
                                   int64_t*         out_indexed,
                                   int64_t*         out_pending_outbox);

int mf_ai_memory_repo_vector_stats_ex(csilk_db_pool_t* pool,
                                      int64_t          user_id,
                                      int64_t*         out_active,
                                      int64_t*         out_indexed,
                                      int64_t*         out_pending_outbox,
                                      int64_t*         out_failed_outbox);

int mf_ai_memory_repo_last_embedded_dim(csilk_db_pool_t* pool, int64_t user_id);

int mf_ai_memory_repo_archive_expired(
    csilk_db_pool_t* pool, int64_t* out_user_ids, int64_t* out_mem_ids, size_t max_rows, size_t* out_cnt);

int mf_ai_memory_repo_archive_expired_for_user(
    csilk_db_pool_t* pool, int64_t user_id, int64_t* out_mem_ids, size_t max_rows, size_t* out_cnt);

/** Count a user's memories by lifecycle status */
int mf_ai_memory_repo_status_counts(csilk_db_pool_t* pool,
                                    int64_t          user_id,
                                    int64_t*         out_active,
                                    int64_t*         out_candidate,
                                    int64_t*         out_archived);

/** Update associated business entity and stale-reason flags */
int mf_ai_memory_repo_update_link_stale(csilk_db_pool_t* pool,
                                        int64_t          user_id,
                                        int64_t          id,
                                        bool             update_link,
                                        const char*      entity_type,
                                        int64_t          entity_id,
                                        bool             update_stale,
                                        const char*      stale_reason);

/** Enqueue a vector sync Outbox task (op: upsert / delete / purge_user) */
int mf_ai_memory_outbox_enqueue(
    csilk_db_pool_t* pool, int64_t user_id, int64_t memory_id, const char* op, const char* payload_json);

/** Fetch pending Outbox tasks (attempts < 5) */
csilk_json_t* mf_ai_memory_outbox_fetch_pending(csilk_db_pool_t* pool, int limit);

int mf_ai_memory_outbox_delete(csilk_db_pool_t* pool, int64_t outbox_id);

int mf_ai_memory_outbox_mark_failed(csilk_db_pool_t* pool, int64_t outbox_id, const char* err_msg);

/** Re-enqueue all of a user's active enabled memories for vector index sync */
int mf_ai_memory_outbox_enqueue_reindex_user(csilk_db_pool_t* pool, int64_t user_id);

int mf_ai_memory_outbox_retry_failed(csilk_db_pool_t* pool, int64_t user_id);

int64_t mf_ai_memory_repo_count_stale_model(csilk_db_pool_t* pool, int64_t user_id, const char* current_model);

int mf_ai_memory_repo_clear_embedded_all(csilk_db_pool_t* pool);

csilk_json_t* mf_ai_memory_repo_list_users_with_links(csilk_db_pool_t* pool, int limit);

/** Archive a memory with reason and merge-target ID */
int mf_ai_memory_repo_archive_with_meta(
    csilk_db_pool_t* pool, int64_t user_id, int64_t id, const char* archive_reason, int64_t merged_into_id);

/** Clear archive reason and merge target (reactivation) */
int mf_ai_memory_repo_clear_archive_meta(csilk_db_pool_t* pool, int64_t user_id, int64_t id);

/** Increment hit count (heat merge from a duplicate into the primary entry) */
int mf_ai_memory_repo_add_hits(csilk_db_pool_t* pool, int64_t user_id, int64_t id, int64_t delta_hits);

/** User IDs with active or candidate memories (decay / merge sweeps) */
csilk_json_t* mf_ai_memory_repo_list_consolidation_users(csilk_db_pool_t* pool, int limit);
csilk_json_t* mf_ai_memory_repo_list_consolidation_users_after(csilk_db_pool_t* pool,
                                                               int64_t           after_user_id,
                                                               int               limit);

#ifdef __cplusplus
}
#endif
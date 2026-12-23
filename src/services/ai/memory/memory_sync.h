/**
 * @file memory_sync.h
 * @brief AI memory vector sync async Outbox coordinator (single-connection SQLite thread safety: worker only does HTTP, main thread serically touches DB)
 */
#pragma once
#include "common/pool_fwd.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the vector sync background worker thread (called in ai_init)
 */
void ai_memory_sync_init(void);

/**
 * @brief Stop and clean up the vector sync background worker thread (called in ai_shutdown)
 */
void ai_memory_sync_shutdown(void);

/**
 * @brief Main thread: serially write worker-staged completion/failure results back to the DB Outbox and memory metadata
 */
void ai_memory_sync_flush_completions(csilk_db_pool_t* pool);

/**
 * @brief Main thread: flush the last completed item, fetch pending Outbox items and snapshot config to dispatch background sync
 */
void ai_memory_sync_kick(csilk_db_pool_t* pool);

/**
 * @brief Main thread: synchronously process one round of pending Outbox items (mainly for unit tests and explicit rebuilds)
 * @return number of items successfully processed (-1 on error)
 */
int ai_memory_sync_process_pending_sync(csilk_db_pool_t* pool);

/**
 * @brief Periodic maintenance: archive expired memories and trigger Outbox sync (called by main/scheduler thread)
 */
int ai_memory_sync_maintenance(csilk_db_pool_t* pool);

/**
 * @brief After a user is cascade-deleted, clean residual points in the external vector store (best effort, does not block deletion)
 */
void ai_memory_sync_on_user_purged(int64_t user_id);

#ifdef __cplusplus
}
#endif

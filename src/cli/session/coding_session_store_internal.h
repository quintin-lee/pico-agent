#pragma once

#include "cli/session/coding_session.h"
#include "cli/session/coding_session_store.h"
#include "csilk/csilk.h"

#include <stdbool.h>
#include <stdint.h>

/* Canonical cli_sessions metadata projection shared by CRUD queries. */
#define CLI_STORE_META_COLUMNS                                                                   \
    "id, workspace_root, title, provider, model, reasoning_effort, git_branch, git_commit, "    \
    "forked_from, worktree_base_repo, worktree_name, sandbox, approval, created_at, updated_at, " \
    "updated_at_ms, saved_seq, message_count, total_tokens, prompt_tokens, completion_tokens, "  \
    "cached_tokens, reasoning_tokens, compact_count, last_prompt_tokens, total_cost, "           \
    "last_response_id"

/* Lifecycle / locking (coding_session_store.c). All *_locked helpers require the store lock. */
void             pico_cli_store_lock(void);
void             pico_cli_store_unlock(void);
csilk_db_pool_t* pico_cli_store_open_locked(void);
int              pico_cli_store_tx_begin(csilk_db_pool_t* pool);
int              pico_cli_store_tx_commit(csilk_db_pool_t* pool);
void             pico_cli_store_tx_rollback(csilk_db_pool_t* pool);

/* Dedicated CLI schema loader (coding_session_store_migrations.c). */
int pico_cli_store_run_migrations(csilk_db_pool_t* pool);

/* FTS5 trigram session search (coding_session_store_fts.c). Require store lock. */
int           pico_cli_fts_replace_session(csilk_db_pool_t* pool,
                                           const char*        session_id,
                                           const csilk_json_t* history);
int           pico_cli_fts_delete_session(csilk_db_pool_t* pool, const char* session_id);
csilk_json_t* pico_cli_fts_search(csilk_db_pool_t* pool, const char* query, int limit);
int           pico_cli_fts_reindex_all(csilk_db_pool_t* pool);

/* Legacy JSON one-time import (coding_session_store_import.c). Requires store lock. */
void pico_cli_store_import_legacy_locked(csilk_db_pool_t* pool);

/* Persistent input history (coding_session_store_history.c).
 * The import helper requires the store lock; append/load take it themselves. */
void   pico_cli_store_history_import_locked(csilk_db_pool_t* pool);
int    pico_cli_store_history_append(const char* line);
size_t pico_cli_store_history_load(char** out_items, size_t max_items);

/* Insert/replace one session + message rows. Caller owns the transaction. */
int pico_cli_store_insert_session_locked(csilk_db_pool_t*        pool,
                                         const pico_cli_session_meta_t* meta,
                                         const csilk_json_t*     history,
                                         int64_t                 created_at,
                                         int64_t                 updated_at,
                                         int64_t                 updated_at_ms,
                                         int64_t                 saved_seq);

/* Append the session_saved rollout event for normal save/rename (not import). */
void pico_cli_store_emit_saved_event(const pico_cli_session_meta_t* meta);

/* ------------------------------------------------------------------ */
/* Desktop catalog + memories (coding_session_store_catalog.c,         */
/* coding_session_store_memories.c, coding_session_store_data_import.c) */
/* ------------------------------------------------------------------ */

/* One-time legacy JSON import for desktop catalog + memories files.
 * Requires the store lock; called from open_locked after session/history import. */
void pico_cli_store_catalog_import_locked(csilk_db_pool_t* pool);
void pico_cli_store_memories_import_locked(csilk_db_pool_t* pool);

/* cli_data_imports tombstone markers (coding_session_store_data_import.c).
 * Require the store lock. */
bool pico_cli_store_data_has_mark_locked(csilk_db_pool_t* pool, const char* marker);
void pico_cli_store_data_set_mark_locked(csilk_db_pool_t* pool, const char* marker);

/* Per-item catalog row inserts (coding_session_store_catalog.c), shared by
 * the CRUD saves and the one-time JSON import. Caller owns the transaction. */
int pico_cli_store_catalog_insert_project_item_locked(csilk_db_pool_t* pool,
                                                      const csilk_json_t* it);
int pico_cli_store_catalog_insert_entry_item_locked(csilk_db_pool_t* pool,
                                                    const csilk_json_t* it);
int pico_cli_store_catalog_insert_plugin_item_locked(csilk_db_pool_t* pool,
                                                     const csilk_json_t* it);

/* One memories row insert (coding_session_store_memories.c). Caller owns tx. */
int pico_cli_store_memories_insert_item_locked(csilk_db_pool_t*   pool,
                                               const coding_memory_entry_t* e,
                                               const char*        content_norm);

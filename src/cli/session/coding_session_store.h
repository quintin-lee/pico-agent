#pragma once

/**
 * @file coding_session_store.h
 * @brief Dedicated SQLite store for CLI/TUI session persistence.
 *
 * Sessions live in an independent SQLite database (default: "sessions.db"
 * sibling to the session directory, e.g. ~/.pico-agent/sessions.db; override
 * with PICO_AGENT_CLI_SESSIONS_DSN). Its schema lives in sql/cli_sessions and
 * is migrated by the store's own loader and ledger; it never shares the
 * web/serve database or migration chain.
 *
 * Metadata lives in `cli_sessions`, message payloads in
 * `cli_session_messages(session_id, seq)` (cascade-deleted with the session),
 * and one-time legacy JSON imports/tombstones in `cli_session_imports`.
 * Callers only fall back to the legacy JSON file backend when this store is
 * unavailable (pool cannot be opened).
 */

#include "cli/session/coding_session.h"
#include "csilk/csilk.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize the CLI-local pool + independent migrations + one-time JSON import. Idempotent. 0 = ok. */
int pico_cli_store_init(void);

/** True when the SQLite store is usable (pool initialized). */
bool pico_cli_store_ready(void);

/** Release the CLI-local pool on shutdown (WAL checkpoint + close). Safe to call twice. */
void pico_cli_store_shutdown(void);

/** UPSERT full session (meta + message rows) inside one transaction. 0 = ok. */
int pico_cli_store_save(const pico_cli_session_meta_t* meta, const csilk_json_t* history);

/** Load session; returns malloc'd history array (caller frees) or NULL. 0 = ok. */
int pico_cli_store_load(const char* id, pico_cli_session_meta_t* out_meta, csilk_json_t** out_history);

/** List session metas (newest first), optionally filtered by workspace_root. */
int pico_cli_store_list(const char* workspace_root, pico_cli_session_meta_t* out_items, size_t max_items);

/** Resolve id or unique prefix to full id. Returns malloc'd string or NULL. */
char* pico_cli_store_resolve_id(const char* id_or_prefix);

/** Rename session title and bump ordering timestamp. 0 = ok, -1 = not found/error. */
int pico_cli_store_rename(const char* id, const char* new_title);

/** Delete session row + auxiliary files (keeps legacy JSON backup). 0 = ok, -1 = not found/error. */
int pico_cli_store_delete(const char* id);

#ifdef __cplusplus
}
#endif

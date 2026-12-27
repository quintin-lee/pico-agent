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
#include "services/ai/coding/context/coding_memories.h"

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

/** FTS5 trigram substring search over past session message content. Returns a
 *  malloc'd JSON array of {session_id, seq, body} rows ordered by rank (caller
 *  frees) or NULL on error. Lazily rebuilds the index when it is empty but
 *  messages exist. `limit` is clamped to 1..50. */
csilk_json_t* pico_cli_session_search(const char* query, int limit);

/* ------------------------------------------------------------------ */
/* Thread-host desktop catalog (cli_catalog_*). The list/save JSON      */
/* shapes mirror the legacy desktop JSON item objects, so callers can   */
/* reuse their existing parsers/builders.                               */
/* ------------------------------------------------------------------ */

/** List projects as a JSON array ({id,name,path,addedAt,lastOpenedAt,sortOrder}).
 *  Caller frees with csilk_json_free; NULL on error. */
csilk_json_t* pico_cli_store_catalog_projects_list(void);

/** Replace all projects from a JSON array (single transaction). 0 = ok. */
int pico_cli_store_catalog_save_projects(const csilk_json_t* projects_arr);

/** List thread entries as a JSON array (legacy entry object shape). Caller frees. */
csilk_json_t* pico_cli_store_catalog_entries_list(void);

/** Replace all thread entries from a JSON array (single transaction). 0 = ok. */
int pico_cli_store_catalog_save_entries(const csilk_json_t* entries_arr);

/** List installed plugins as a JSON array of the full legacy records. Caller frees. */
csilk_json_t* pico_cli_store_catalog_plugins_list(void);

/** Replace the installed-plugin registry from a JSON array (single transaction). 0 = ok. */
int pico_cli_store_catalog_plugins_save(const csilk_json_t* installed_arr);

/** True once the catalog has been initialized (imported or first DB save).
 *  1 = initialized, 0 = not, -1 = error. Mirrors "projects.json exists". */
int pico_cli_store_catalog_initialized(void);

/* ------------------------------------------------------------------ */
/* CLI/workspace memories (cli_memories). entry.workspace_root carries  */
/* the canonical workspace key; content_norm is the caller-computed     */
/* normalized text used for same-bucket dedup.                          */
/* ------------------------------------------------------------------ */

/** Upsert with normalized-content dedup; returns the final id in out_id.
 *  0 = ok, 1 = 200-entry limit reached, -1 = error. */
int pico_cli_store_memories_save(const coding_memory_entry_t* in,
                                 const char*                  content_norm,
                                 char*                        out_id,
                                 size_t                       id_cap);

/** List entries matching ws_key (+ global when include_global), ordered
 *  pinned-first, workspace-before-global, newest updated_at, id ascending. 0 = ok. */
int pico_cli_store_memories_list(const char*            ws_key,
                                 bool                   include_global,
                                 coding_memory_entry_t* out_items,
                                 size_t                 max_items,
                                 size_t*                out_count);

/** Delete by id. 0 = ok, 1 = not found, -1 = error. */
int pico_cli_store_memories_delete(const char* id);

/** Clear workspace (+ global) entries; reports the removed count. 0 = ok. */
int pico_cli_store_memories_clear(const char* ws_key,
                                  bool        include_global,
                                  size_t*     out_removed);

#ifdef __cplusplus
}
#endif

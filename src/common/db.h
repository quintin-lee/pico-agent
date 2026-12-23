#pragma once

/**
 * @file db.h
 * @brief Database connection pool lifecycle, migration execution and result field type conversion utility interface
 *
 * Wraps initialization of the underlying csilk_db connection pool singleton, PostgreSQL/SQLite driver adaptation,
 * multi-version hot migration execution, and helpers to safely extract numeric/boolean types from JSON result sets.
 */

#include "csilk/drivers/db.h"
#include "common/db_params.h"
#include "csilk/core/log.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/**
 * @brief Initialize the global database connection pool singleton
 *
 * Loads the database driver (SQLite or PostgreSQL) based on environment variables (PICO_AGENT_DB_DRIVER, PICO_AGENT_DB_DSN),
 * establishes the connection pool and configures basic PRAGMA optimizations (WAL mode, busy timeout, etc.).
 *
 * @param[out] out_pool address to receive the newly created connection pool instance pointer
 *
 * @return int status code
 * @retval 0 initialization succeeded
 * @retval -1 initialization failed (unsupported driver, connection failure or config error)
 *
 * @note Memory ownership: maintains an internal static global pool singleton exposed via out_pool; destroy before process exit.
 * @note Thread safety: should be called once during single-threaded startup.
 */
int db_init(csilk_db_pool_t** out_pool);

/**
 * @brief Execute full and incremental SQL data migrations against the current connection pool
 *
 * Automatically detects the database type (SQLite or PostgreSQL), reads the corresponding migration scripts (migration.sql / migration_postgres.sql),
 * and idempotently executes schema initialization, column additions (ALTER TABLE), FK rewrites and base data backfill.
 *
 * @param[in] pool database connection pool pointer, must not be NULL
 *
 * @return int status code
 * @retval 0 migration succeeded
 * @retval -1 migration failed (script not found or SQL error)
 *
 * @note Thread safety: should run during single-threaded startup to avoid conflicts with concurrent business reads/writes.
 */
int db_run_migrations(csilk_db_pool_t* pool);

/**
 * @brief Self-heal schema_migrations.checksum: correct drifted records with the canonical checksum from the csilk migration engine.
 *        Called by db-wait.sh before app startup to avoid a psql dependency; fails fast if a recorded migration file is missing on disk.
 * @return 0 on success (including skip for brand-new DB); -1 on failure
 */
int db_heal_migration_checksums(csilk_db_pool_t* pool);

/**
 * @brief Converge known equivalent historical migration checksums (e.g. the 4a2880af temporarily rewritten PG V026/V034)
 *        to canonical checksums exactly, without affecting any other tamper detection.
 *
 * @param[in] pool    database connection pool pointer
 * @param[in] dialect target dialect name (NULL uses the pool's driver name; non-NULL is for unit tests only)
 * @return int number of rows converged (>= 0), or -1 on invalid parameters or execution error
 */
int db_reconcile_known_migration_checksums(csilk_db_pool_t* pool, const char* dialect);

/**
 * @brief Execute a SQLite WAL log checkpoint and truncate flush (PRAGMA wal_checkpoint(TRUNCATE))
 *
 * Fully merges and flushes unsynced pages from the current WAL log into the main database file and truncates the WAL file to 0 bytes.
 * Call on shutdown, before power-loss protection or before backup to ensure the on-disk database is fully consistent.
 *
 * @param[in] pool database connection pool pointer
 * @return int status code (0 on success or safe skip for non-SQLite driver, -1 on failure)
 */
int db_wal_checkpoint(csilk_db_pool_t* pool);

/**
 * @brief Get the initialized global database connection pool singleton pointer
 *
 * @return csilk_db_pool_t* global connection pool pointer; NULL if not initialized
 *
 * @note Memory ownership: returns internal singleton pointer; callers must never free it.
 * @note Thread safety: read-only access to global pointer, thread-safe after initialization.
 */
csilk_db_pool_t* db_get_pool(void);

/**
 * @brief Query whether the current database driver is PostgreSQL
 *
 * @return int driver identifier
 * @retval 1 running in PostgreSQL mode
 * @retval 0 running in SQLite mode
 *
 * @note Thread safety: read-only access, thread-safe.
 */
int db_is_postgres(void);

/**
 * @brief Redact plaintext passwords in a database connection string (DSN), supporting URL and libpq key=value formats
 */
void db_redact_dsn(const char* dsn, char* out, size_t out_sz);

/* =========================================================================
 * Transaction Scope & Savepoint Guard
 * ========================================================================= */

/**
 * @brief Unified database connection pool abstract type alias for pico-agent
 *
 * Provides a uniform semantic abstraction for pool handles, paired with db_tx_scope_t.
 */
typedef csilk_db_pool_t*    mf_db_pool_t;
typedef csilk_db_tx_scope_t db_tx_scope_t;

/**
 * @brief Check whether the current underlying connection is inside an active transaction block
 * @param pool database connection pool pointer
 * @return 1 inside a transaction, 0 in autocommit mode
 */
int db_in_transaction(csilk_db_pool_t* pool);

/**
 * @brief Begin a transaction or nested savepoint scope
 * If already in a transaction, creates a SAVEPOINT named name;
 * otherwise executes BEGIN TRANSACTION.
 *
 * @param pool database connection pool
 * @param name savepoint prefix name (e.g. ai_memory_upsert)
 * @param scope output scope control block
 * @return 0 on success, -1 on failure
 */
int db_tx_scope_begin(csilk_db_pool_t* pool, const char* name, db_tx_scope_t* scope);

/**
 * @brief Commit a transaction or release a savepoint
 * For a savepoint, executes RELEASE SAVEPOINT <name>;
 * for a top-level transaction, executes COMMIT.
 *
 * @param pool database connection pool
 * @param scope scope control block
 * @return 0 on success, -1 on failure
 */
[[nodiscard]] int db_tx_scope_commit(csilk_db_pool_t* pool, db_tx_scope_t* scope);

/**
 * @brief Roll back a transaction or savepoint
 * For a savepoint, executes ROLLBACK TO SAVEPOINT <name> and releases the savepoint;
 * for a top-level transaction, executes ROLLBACK.
 *
 * @param pool database connection pool
 * @param scope scope control block
 * @return 0 on success, -1 on failure
 */
int db_tx_scope_rollback(csilk_db_pool_t* pool, db_tx_scope_t* scope);

/**
 * @section csilk_json_db_contract csilk JSON ownership model and DB driver layer type contract
 *
 * [IMPORTANT - read thoroughly before modifying any repository/usecase-layer JSON handling]
 *
 * 1. Result set types vary by driver (state after csilk#2 fix):
 *    - SQLite driver (sqlite_stmt_query_json in deps/csilk/src/drivers/db/sqlite.c)
 *      builds nodes by true column type: SQLITE_INTEGER -> int, SQLITE_FLOAT -> number,
 *      SQLITE_NULL -> null, SQLITE_TEXT/BLOB -> string.
 *    - PostgreSQL driver (pg_result_to_json in postgres.c) still builds every non-NULL column
 *      as a string node.
 *    - csilk_db_query_json (legacy parameterless path) also stringifies everything.
 *    Therefore **the same repository code may get an int under SQLite and a string under PG**.
 *
 * 2. Reading any DB field must go through db_get_num / db_get_int / db_get_bool:
 *    they transparently parse int / number / string / bool nodes and are the only correct entry point
 *    to eliminate the dual-engine discrepancy. Never call csilk_json_get_number() directly (returns 0.0 for string
 *    nodes) or csilk_json_get_int() (pico_agent_core enables compile-time poison and check_db_contract.sh enforces
 *    it repo-wide), and never assume a field is 'always a string / always a number'.
 *
 * 3. JSON composite columns in DB (tags, config_json, metadata, etc.):
 *    Under both paths these are [unparsed JSON string scalars] - the SQLite driver builds TEXT/BLOB
 *    columns as string nodes and the PG driver builds all columns as string nodes. Before delivering to the
 *    frontend they must be deserialized with csilk_json_parse() and attached as real array/object.
 *    Unified approach: check csilk_json_is_array/is_object first; if matched, deep-copy and use;
 *    otherwise get the string and parse.
 *    To have the driver produce native array/object directly, use csilk_db_query_param_json_with_columns()
 *    to explicitly declare JSON column names and avoid writing parse by hand everywhere.
 *
 * 4. Container mount transfers ownership (Ownership Transfer):
 *    Calling csilk_json_array_append(arr, item) or csilk_json_add_object(obj, key, child) transfers child ownership to
 *    the parent container. Freeing the parent recursively frees all children. Never call csilk_json_free() on a
 *    child separately after mounting (causes Double-Free).
 *
 * 5. Borrowed views vs cross-document deep copy (View vs Deep-Copy):
 *    csilk_json_get(obj, key) and csilk_json_array_get(arr, idx) return borrowed view pointers whose lifetime is
 *    tied to the original document; never free them separately.
 *    To mount a child node from one document into another independent document, call csilk_json_copy(view) for a
 *    cross-document deep copy; never directly reuse a pointer across documents, or the original document being
 *    freed will cause a dangling reference and Use-After-Free (UAF).
 */

/**
 * @brief Safely extract a floating-point value from a result row's JSON object
 *
 * Wraps csilk_json_as_double, transparently parsing number, boolean and textual numeric values.
 *
 * @param[in] obj result row JSON object pointer
 * @param[in] key column/field key name
 *
 * @return double parsed floating-point value; 0.0 if the field is missing or empty
 *
 * @note Thread safety: pure read-only parsing, thread-safe.
 */
static inline double
db_get_num(const csilk_json_t* obj, const char* key)
{
    return csilk_json_as_double(csilk_json_get(obj, key), 0.0);
}

/**
 * @brief Safely extract a 64-bit integer value from a result row's JSON object
 *
 * Wraps csilk_json_as_int64, transparently parsing integer, number, boolean and textual numeric values.
 *
 * @param[in] obj result row JSON object pointer
 * @param[in] key column/field key name
 *
 * @return int64_t parsed integer; 0 if the field is missing or empty
 *
 * @note Thread safety: pure read-only parsing, thread-safe.
 */
static inline int64_t
db_get_int(const csilk_json_t* obj, const char* key)
{
    return csilk_json_as_int64(csilk_json_get(obj, key), 0);
}

/**
 * @brief Safely extract a boolean value from a result row's JSON object
 *
 * Wraps csilk_json_as_bool, recognizing JSON boolean nodes, non-zero numbers and textual strings.
 *
 * @param[in] obj result row JSON object pointer
 * @param[in] key column/field key name
 *
 * @return int boolean value (1 for true, 0 for false)
 *
 * @note Thread safety: pure read-only parsing, thread-safe.
 */
static inline int
db_get_bool(const csilk_json_t* obj, const char* key)
{
    return csilk_json_as_bool(csilk_json_get(obj, key), false) ? 1 : 0;
}

#if defined(PICO_AGENT_STRICT_DB_JSON) && (defined(__GNUC__) || defined(__clang__))
#pragma GCC poison csilk_json_get_number csilk_json_get_int
#endif

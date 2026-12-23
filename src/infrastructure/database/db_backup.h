#pragma once

/**
 * @file db_backup.h
 * @brief SQLite official online hot backup engine, atomic write and history rotation interface
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "csilk/csilk.h"
#include "csilk/drivers/db.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Validate a backup filename and prevent path traversal
 * Only letters, digits, underscore, hyphen and dot are allowed, must end with .db, length 5 to 128 characters.
 *
 * @param filename filename to validate
 * @return true valid, false contains illegal characters or possible path traversal
 */
bool db_backup_is_valid_filename(const char* filename);

/**
 * @brief Execute an SQLite official online hot backup (chunked copy with micro-sleep to yield locks)
 * First writes to a .db.tmp temporary file, then atomically renames to a standard .db file on completion.
 * Automatically rotates to keep the 7 most recent backups on success.
 *
 * @param pool database connection pool pointer
 * @param backup_dir directory storing backup files (default "data/backups")
 * @param out_filename buffer receiving the generated backup filename
 * @param out_filename_size buffer size
 * @return 0 on success, -1 on failure
 */
int db_backup_create(csilk_db_pool_t* pool,
                     const char*      backup_dir,
                     char*            out_filename,
                     size_t           out_filename_size);

/**
 * @brief Get current database storage metrics, WAL size, remaining disk space and backup history list
 *
 * @param pool database connection pool pointer
 * @param backup_dir directory storing backup files
 * @param out_status output JSON containing db_driver, db_size, wal_size, disk_free_bytes, backup_count, backups
 * @return 0 on success, -1 on failure
 */
int db_backup_get_status(csilk_db_pool_t* pool, const char* backup_dir, csilk_json_t** out_status);

/**
 * @brief Automatically rotate and clean old backups in ascending mtime order beyond max_keep
 *
 * @param backup_dir directory storing backup files
 * @param max_keep maximum number of backups to keep (default 7)
 * @return 0 on success, -1 on failure
 */
int db_backup_rotate(const char* backup_dir, int max_keep);

/**
 * @brief Delete a specified backup file (protected by strict anti-path-traversal validation)
 *
 * @param backup_dir directory storing backup files
 * @param filename file name
 * @return 0 on success, -1 on failure
 */
int db_backup_delete(const char* backup_dir, const char* filename);

/**
 * @brief Open a path in read-only mode and run PRAGMA integrity_check(1) to verify backup integrity
 *
 * @param filepath SQLite database file path to validate
 * @param out_err optional error output buffer (may be NULL)
 * @param err_cap error buffer capacity
 * @return 0 intact and valid, -1 corrupted, unopenable or not a valid SQLite file
 */
int db_backup_verify_file(const char* filepath, char* out_err, size_t err_cap);

/**
 * @brief Validate the integrity of a specified backup file under backup_dir (protected by anti-path-traversal validation)
 *
 * @param backup_dir directory storing backup files
 * @param filename backup filename
 * @param out_err optional error output buffer (may be NULL)
 * @param err_cap error buffer capacity
 * @return 0 intact and valid, -1 validation failed or invalid filename
 */
int db_backup_verify(const char* backup_dir, const char* filename, char* out_err, size_t err_cap);

#ifdef __cplusplus
}
#endif

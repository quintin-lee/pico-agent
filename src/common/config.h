#pragma once

/**
 * @file config.h
 * @brief Lightweight JSON config file read/write utility interface
 *
 * Provides a simple key-value extraction function (config_get_str) without depending on a heavy JSON parser,
 * and a write function (config_set) based on csilk JSON construction and config file persistence.
 */

#include <stddef.h>
#include "infrastructure/config/secret.h"

/**
 * @brief Read a string config value from a specified JSON config file
 *
 * Opens and reads the config file, locates the target key via a simple quoted-key matching pattern, and extracts the corresponding string value into a buffer.
 *
 * @param[in] path absolute or relative filesystem path of the JSON config file (e.g. "config/db.json")
 * @param[in] key config key name to look up (e.g. "driver", "dsn")
 * @param[out] out character output buffer to receive the config value
 * @param[in] out_size capacity of the output buffer in bytes
 *
 * @return int status code
 * @retval 0 successfully read and written to out buffer (NUL-terminated)
 * @retval -1 read failed (file missing, target key absent, buffer overflow, or parse error); out is set to empty string ""
 *
 * @note Memory ownership: caller is responsible for allocating and managing the out buffer.
 * @note Thread safety: read-only file operation without cross-thread/process file locking; synchronize concurrent modifications externally.
 */
int config_get_str(const char* path, const char* key, char* out, size_t out_size);

/**
 * @brief Write or overwrite a key-value pair in a JSON config file
 *
 * Accepts a NULL-terminated flat key-value array, automatically creates parent directories and serializes the pairs into a formatted JSON file.
 *
 * @param[in] path target output file path (e.g. "config/db.json")
 * @param[in] kv NULL-terminated flat string array in the form: key1, value1, key2, value2, ..., NULL
 *
 * @return int status code
 * @retval 0 write succeeded
 * @retval -1 write failed (invalid parameters, directory creation failure, no write permission, or serialization error)
 *
 * @note Memory ownership: uses csilk JSON serialization internally and frees its own memory; does not take ownership of kv pointers.
 * @note Thread safety: non-atomic write, does not support concurrent lock-free writes.
 */
int config_set(const char* path, const char** kv);

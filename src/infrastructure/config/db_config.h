#pragma once

/**
 * @file db_config.h
 * @brief Database configuration and migration initialization interface
 *
 * Provides DB connection pool config initialization and migration script execution interfaces,
 * wrapping calls to the underlying common database module (common/db.h).
 */

#include "csilk/drivers/db.h"

/**
 * @brief Initialize the database connection pool configuration
 *
 * Creates and initializes the DB connection pool from environment variables (PICO_AGENT_DB_DRIVER / PICO_AGENT_DB_DSN).
 * Supports SQLite and PostgreSQL drivers.
 *
 * @param[out] out_pool address of the pool pointer, assigned the newly created instance on success
 *
 * @return int status code
 * @retval 0 initialization succeeded
 * @retval -1 initialization failed (config read failure, driver not enabled or pool creation failure)
 *
 * @note Memory ownership: on success, ownership of *out_pool belongs to the caller and must be released at exit.
 * @note Thread safety: call during single-threaded initialization; concurrent calls may cause resource races.
 */
int db_config_init(csilk_db_pool_t** out_pool);

/**
 * @brief Execute database migration scripts
 *
 * Runs the preset SQL migration scripts (SQLite or PostgreSQL) against the current pool,
 * creating the required tables and initial columns.
 *
 * @param[in] pool database connection pool pointer, must not be NULL
 *
 * @return int status code
 * @retval 0 migration succeeded
 * @retval -1 migration failed (SQL syntax error, connection interrupted or insufficient permissions)
 *
 * @note Memory ownership: does not change ownership of pool.
 * @note Thread safety: run single-threaded at service startup to avoid schema lock conflicts from concurrent migrations.
 */
int db_config_run_migrations(csilk_db_pool_t* pool);

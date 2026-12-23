/**
 * @file db_config.c
 * @brief Database configuration and migration initialization implementation
 *
 * Implements configuration-layer DB connection pool initialization and database table migration calls,
 * serving as an adapter between the application startup config flow and the underlying common/db module.
 */

#include "infrastructure/config/db_config.h"
#include "common/db.h"
#include <stdio.h>

/**
 * @brief Initialize the database connection pool configuration
 *
 * Forwards to db_init in the common database module to initialize the pool.
 *
 * @param[out] out_pool output parameter receiving the initialized connection pool pointer
 * @return int 0 on success, -1 on failure
 */
int
db_config_init(csilk_db_pool_t** out_pool)
{
    return db_init(out_pool);
}

/**
 * @brief Execute database migration scripts
 *
 * Forwards to db_run_migrations in the common database module.
 *
 * @param[in] pool database connection pool pointer
 * @return int 0 on success, -1 on failure
 */
int
db_config_run_migrations(csilk_db_pool_t* pool)
{
    return db_run_migrations(pool);
}

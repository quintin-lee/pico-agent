#pragma once

/**
 * @file pool_fwd.h
 * @brief Zero-dependency opaque forward declaration for database connection pool.
 *
 * Allows domain/ and application/ headers to enforce compile-time type safety
 * on database pool handles without pulling in csilk driver or infrastructure headers.
 */

typedef struct csilk_db_pool_s csilk_db_pool_t;

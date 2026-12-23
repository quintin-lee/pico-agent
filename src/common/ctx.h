#pragma once

/**
 * @file ctx.h
 * @brief Request context helper utilities and permission check interface
 *
 * Provides inline helpers to quickly extract the authenticated user ID and build SQL parameters from an HTTP request context.
 */

#include "csilk/csilk.h"
#include "common/jwt.h"
#include "common/request_body.h"
#include "common/response.h"
#include "common/db.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * @brief Extract the authenticated user ID from the request context
 *
 * Retrieves the user ID validated by JWT middleware from the HTTP request context.
 * If extraction fails (not logged in or invalid token), automatically sends a 401 Unauthorized response to the client.
 *
 * @param[in,out] c csilk HTTP context pointer, must not be NULL
 *
 * @return int64_t user ID
 * @retval >0 extracted user primary key ID
 * @retval -1 extraction failed (unauthenticated), 401 response already sent
 *
 * @note Thread safety: thread-safe; reads only the current request context.
 */
static inline int64_t
ctx_user_id(csilk_ctx_t* c)
{
    int64_t uid = jwt_get_user_id(c);
    if (uid <= 0) {
        respond_unauthorized(c);
        return -1;
    }
    return uid;
}

/**
 * @brief Format an int64_t user ID as a fixed-length string
 *
 * Convenience helper for building parameterized SQL query argument arrays.
 *
 * @param[in] user_id target user ID
 * @param[out] out character array to receive the formatted string (at least 32 bytes)
 *
 * @note Memory ownership: buffer provided by caller.
 */
static inline void
ctx_uid_str(int64_t user_id, char out[static 32])
{
    snprintf(out, 32, "%lld", (long long)user_id);
}

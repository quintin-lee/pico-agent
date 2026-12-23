#pragma once

/**
 * @file jwt_middleware.h
 * @brief JWT authentication and token state validation middleware interface
 *
 * Parses Bearer JWT tokens from HTTP requests, verifies signature and expiry,
 * and compares against the user's token_version in the DB for immediate revocation detection.
 */

#include "csilk/csilk.h"

/**
 * @brief Global JWT authentication middleware wrapper
 *
 * Intercepts requests and performs authentication:
 * 1. Checks whether the route is in the unauthenticated public whitelist (login, register, system status,
 *    public key retrieval, 2FA login verification, OAuth callbacks, etc.).
 * 2. Verifies PICO_AGENT_JWT_SECRET is configured.
 * 3. Extracts "Bearer <token>" from the Authorization header and verifies HS256 signature and exp.
 * 4. On success stores jwt_payload in the request context and extracts user_id.
 * 5. Queries the DB to verify the token's version (v) matches users.token_version.
 *
 * @param[in,out] c csilk HTTP context pointer, must not be NULL
 *
 * @note On auth failure directly returns 401 Unauthorized or 500 Internal Server Error and aborts the pipeline (csilk_abort).
 * @note Thread safety: thread-safe.
 */
void jwt_middleware_wrapper(csilk_ctx_t* c);

/**
 * @brief Administrator-only JWT + role='admin' auth middleware (for diagnostic routes such as /csilk-admin)
 *
 * @param[in,out] c csilk HTTP context pointer
 */
void jwt_admin_middleware_wrapper(csilk_ctx_t* c);

/**
 * @brief Proactively invalidate a user's process-local token_version cache entry (effective immediately on logout/password change/2FA disable)
 */
void jwt_middleware_invalidate_user(int64_t user_id);

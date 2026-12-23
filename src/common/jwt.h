#pragma once

/**
 * @file jwt.h
 * @brief JWT token generation and user info extraction utility interface
 *
 * Provides HS256 JWT issuance based on the PICO_AGENT_JWT_SECRET environment variable,
 * and a shortcut to extract user_id from an authenticated request context.
 */

#include "csilk/csilk.h"
#include "csilk/middleware/jwt.h"

/** Default Web/PC Access Token lifetime: 24 hours (86400 seconds) */
#define MF_JWT_DEFAULT_TTL_SEC 86400

/** Mobile fingerprint/biometric Refresh Token lifetime: 30 days (2592000 seconds) */
#define MF_MOBILE_REFRESH_TTL_SEC 2592000

/**
 * @brief Generate a signed JWT auth token for a user and version (default 24h lifetime)
 *
 * Builds a JSON payload containing sub (user ID), iat (issued-at timestamp), exp (expiration timestamp)
 * and v (token version for bulk invalidation), and signs it with HS256 using the PICO_AGENT_JWT_SECRET environment variable.
 *
 * @param[in,out] c csilk HTTP context pointer, must not be NULL
 * @param[in] user_id target user primary key ID
 * @param[in] token_version current user's token version (from users.token_version)
 *
 * @return char* heap-allocated JWT string, or NULL if the secret is unset or generation fails
 *
 * @note Memory ownership: returned string is heap-allocated and must be freed by the caller with free().
 * @note Thread safety: thread-safe (relies on read-only env access and csilk crypto library).
 */
char* jwt_generate_token(csilk_ctx_t* c, int64_t user_id, int token_version);

/**
 * @brief Generate a JWT auth token with a specified lifetime for a user and version
 *
 * @param[in,out] c csilk HTTP context pointer, may be NULL
 * @param[in] user_id target user primary key ID
 * @param[in] token_version current user's token version
 * @param[in] expire_sec lifetime in seconds (<=0 falls back to MF_JWT_DEFAULT_TTL_SEC)
 *
 * @return char* heap-allocated JWT string, caller must free()
 */
char*
jwt_generate_token_with_ttl(csilk_ctx_t* c, int64_t user_id, int token_version, int expire_sec);

/**
 * @brief Generate a restricted 2FA pending JWT (type: "2fa_pending")
 *
 * Only used by the 2FA verify-login endpoint (/api/auth/2fa/verify-login), with a short lifetime (default 300s);
 * jwt_middleware rejects this token type on all business routes.
 *
 * @param[in,out] c csilk HTTP context pointer, may be NULL
 * @param[in] user_id target user primary key ID
 * @param[in] token_version current user's token version
 * @param[in] expire_sec lifetime in seconds (<=0 defaults to 300)
 *
 * @return char* heap-allocated JWT string, caller must free()
 */
char* jwt_generate_temp_token(csilk_ctx_t* c, int64_t user_id, int token_version, int expire_sec);

/**
 * @brief Generate an IM bot binding-code JWT (type: "im_bind")
 *
 * Only used by IM gateways (QQ / personal WeChat) callbacks /api/im/:platform/{bind,chat}.
 * Short lifetime (default 300s); jwt_middleware only allows this token type on /api/im/ paths,
 * and it cannot access other business endpoints.
 *
 * @param[in,out] c csilk HTTP context pointer, may be NULL
 * @param user_id target user ID
 * @param token_version user's token version
 * @param expire_sec lifetime in seconds (<=0 defaults to 300)
 *
 * @return char* heap-allocated JWT string, caller must free()
 */
char*
jwt_generate_im_bind_token(csilk_ctx_t* c, int64_t user_id, int token_version, int expire_sec);

/**
 * @brief Generate a long-lived IM chat JWT bound to (platform, im_user_id) (type: "im_chat")
 *
 * Only allows /api/im/<platform>/chat and /api/im/tasks/<id>; forbids /bind and admin endpoints.
 */
char* jwt_generate_im_chat_token(csilk_ctx_t* c,
                                 int64_t      user_id,
                                 int          token_version,
                                 const char*  platform,
                                 const char*  im_user_id,
                                 int          expire_sec);

/**
 * @brief Extract the user ID already validated and attached by jwt_middleware from the request context
 *
 * Safely reads the "sub" claim from context attribute "jwt_payload" without destroying or consuming the payload pointer.
 *
 * @param[in,out] c csilk HTTP context pointer, must not be NULL
 *
 * @return int64_t extracted user ID
 * @retval >0 user primary key ID
 * @retval -1 no jwt_payload in context or user not authenticated
 *
 * @note Thread safety: thread-safe; reads only the current request context.
 */
int64_t jwt_get_user_id(csilk_ctx_t* c);

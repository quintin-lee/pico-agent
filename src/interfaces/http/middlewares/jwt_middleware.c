/**
 * @file jwt_middleware.c
 * @brief JWT authentication and token state validation middleware implementation
 *
 * Implements HS256 JWT signature parsing, time validity checks, whitelist route bypass,
 * and token revocation checks based on the database token_version field.
 */

#include "interfaces/http/middlewares/jwt_middleware.h"
#include "common/db.h"
#include "common/jwt.h"
#include "common/token_version_cache.h"
#include "infrastructure/config/secret.h"
#include "csilk/crypto/crypto.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

/**
 * @brief Check whether the version in the JWT payload matches the user's latest token_version in the DB
 *
 * Supports bulk token invalidation on logout, password change or kicking out all sessions.
 *
 * @param[in,out] c HTTP request context pointer (to get jwt_payload from context)
 * @param[in] user_id current request's user ID
 *
 * @return int status code
 * @retval 0 version matches, token valid
 * @retval -1 version mismatch, user not found or payload parse failure, token invalidated
 *
 * @note Internal function; prefers the 2s process-local cache, falling back to a single-row DB query on miss.
 *       Cache lives in common/token_version_cache.{h,c}; invalidation is process-wide broadcast.
 */
static int
jwt_validate_version_num(int64_t user_id, int jwt_version)
{
    int64_t now_ms;
    {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    }

    if (tv_cache_try_get(user_id, jwt_version, now_ms)) {
        return 0;
    }

    csilk_db_pool_t*       pool = db_get_pool();
    const csilk_db_param_t params[] = {db_param_i64(user_id), csilk_db_params_end()};
    csilk_json_t*          row = csilk_db_query_param_json_typed(
        pool,
        "SELECT token_version, COALESCE(disabled, 0) AS disabled FROM users WHERE id=?",
        params);
    int db_version, found;
    if (!row || csilk_json_array_size(row) == 0) {
        if (row) {
            csilk_json_free(row);
        }
        found = 0;
        db_version = 0;
    } else {
        csilk_json_t* r = csilk_json_array_get(row, 0);
        int           disabled = db_get_bool(r, "disabled");
        found = (disabled == 0) ? 1 : 0;
        db_version = (int)db_get_int(r, "token_version");
        csilk_json_free(row);
    }

    tv_cache_put(user_id, db_version, found != 0, now_ms);

    return (found && jwt_version == db_version) ? 0 : -1;
}

void
jwt_middleware_invalidate_user(int64_t user_id)
{
    tv_cache_invalidate(user_id);
}

static bool
is_im_bind_auth_path(const char* path)
{
    if (!path) {
        return false;
    }
    size_t plen = strlen(path);
    /* Strictly match a single-segment platform identifier: /api/im/<platform>/bind-auth (forbid '..' or multiple '/') */
    if (plen <= 18 || strncmp(path, "/api/im/", 8) != 0 ||
        strncmp(path + plen - 10, "/bind-auth", 10) != 0) {
        return false;
    }
    size_t seg_len = plen - 18;
    if (seg_len == 0 || seg_len > 32) {
        return false;
    }
    for (size_t i = 0; i < seg_len; i++) {
        unsigned char ch = (unsigned char)path[8 + i];
        bool          ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

static const char* s_jwt_exclude_paths[] = {"/api/auth/login",
                                            "/api/auth/register",
                                            "/api/system/status",
                                            "/api/system/setup",
                                            "/api/auth/public-key",
                                            "/api/auth/2fa/verify-login",
                                            "/api/auth/oauth/providers",
                                            "/api/auth/oauth/callback",
                                            "/api/auth/mobile/refresh",
                                            "/api/auth/refresh",
                                            "/api/auth/device-ticket/exchange",
                                            NULL};

static bool
jwt_authenticate_ctx(csilk_ctx_t* c, int64_t* out_user_id)
{
    if (!c) {
        return false;
    }

    const char* path = csilk_ctx_get_path(c);
    if (path) {
        for (int i = 0; s_jwt_exclude_paths[i]; i++) {
            if (strcmp(path, s_jwt_exclude_paths[i]) == 0) {
                if (out_user_id) {
                    *out_user_id = 0;
                }
                return true;
            }
        }
        /* P2-A: IM self-service binding endpoint /api/im/{platform}/bind-auth has no JWT (IM user is not
         * logged in), protected by rate limiting + takeover prevention. Strictly validate single-segment platform
         * character set to prevent path traversal. */
        if (is_im_bind_auth_path(path)) {
            if (out_user_id) {
                *out_user_id = 0;
            }
            return true;
        }
        /* Internal gateway routes /api/gateway/ are verified by gateway_auth_check() for X-Gateway-Token in each handler */
        if (strncmp(path, "/api/gateway/", 13) == 0 && strstr(path, "..") == NULL) {
            if (out_user_id) {
                *out_user_id = 0;
            }
            return true;
        }
    }

    const char* secret = config_secret_get("JWT_SECRET", NULL, 0);
    if (!secret || secret[0] == '\0') {
        csilk_json_error(c,
                         CSILK_STATUS_INTERNAL_SERVER_ERROR,
                         "JWT_SECRET is required and must be properly configured");
        csilk_abort(c);
        return false;
    }

    bool is_mcp_path = (path && strcmp(path, "/mcp") == 0);

    const char* auth_header = csilk_ctx_get_header(c, "Authorization");
    if (!auth_header || strncmp(auth_header, "Bearer ", 7) != 0) {
        if (is_mcp_path) {
            /* Pass through unauthenticated so mcp_endpoint_handler returns JSON-RPC -32001 */
            if (out_user_id) {
                *out_user_id = 0;
            }
            return true;
        }
        csilk_json_error(c, CSILK_STATUS_UNAUTHORIZED, "Bearer token required");
        csilk_abort(c);
        return false;
    }
    const char* token = auth_header + 7;

    csilk_jwt_options_t opts = {
        .algorithm = CSILK_JWT_HS256,
        .flags = CSILK_JWT_REQUIRE_EXP,
        .leeway_sec = 0,
    };
    csilk_json_t* payload = csilk_jwt_verify_options(c, token, secret, strlen(secret), &opts);
    if (!payload) {
        if (is_mcp_path) {
            if (out_user_id) {
                *out_user_id = 0;
            }
            return true;
        }
        csilk_json_error(c, CSILK_STATUS_UNAUTHORIZED, "Invalid or expired token");
        csilk_abort(c);
        return false;
    }

    const char* token_type = csilk_json_get_string(payload, "type");
    if (token_type && strcmp(token_type, "2fa_pending") == 0) {
        if (!path || strcmp(path, "/api/auth/2fa/verify-login") != 0) {
            csilk_json_free(payload);
            if (is_mcp_path) {
                if (out_user_id) {
                    *out_user_id = 0;
                }
                return true;
            }
            csilk_json_error(
                c,
                CSILK_STATUS_UNAUTHORIZED,
                "2FA verification required: temporary token cannot access protected endpoints");
            csilk_abort(c);
            return false;
        }
    }
    /* IM binding code (type=im_bind) only allows /api/im/{platform}/bind, /api/im/{platform}/chat and
     * /api/im/tasks/<id>; forbids '..', /api/im/instances, /api/im/bindings* and /api/im/pending-actions*. */
    if (token_type && strcmp(token_type, "im_bind") == 0) {
        if (!path || strncmp(path, "/api/im/", 8) != 0 ||
            strncmp(path, "/api/im/instances", 17) == 0 ||
            strncmp(path, "/api/im/bindings", 16) == 0 ||
            strncmp(path, "/api/im/pending-actions", 23) == 0 || strstr(path, "..") != NULL) {
            csilk_json_free(payload);
            csilk_json_error(c,
                             CSILK_STATUS_UNAUTHORIZED,
                             "IM bind token is only valid for /api/im/* endpoints");
            csilk_abort(c);
            return false;
        }
    }
    /* IM long-lived chat token (type=im_chat) strictly allows only /api/im/{qq,wechat}/{chat,confirm,cancel,pending}
     * and /api/im/tasks/<id>; never allows /bind, /bind-auth or any binding management endpoint. */
    if (token_type && strcmp(token_type, "im_chat") == 0) {
        bool allowed_im_chat =
            (path && strstr(path, "..") == NULL &&
             (strcmp(path, "/api/im/qq/chat") == 0 || strcmp(path, "/api/im/wechat/chat") == 0 ||
              strcmp(path, "/api/im/qq/confirm") == 0 ||
              strcmp(path, "/api/im/wechat/confirm") == 0 ||
              strcmp(path, "/api/im/qq/cancel") == 0 ||
              strcmp(path, "/api/im/wechat/cancel") == 0 ||
              strcmp(path, "/api/im/qq/pending") == 0 ||
              strcmp(path, "/api/im/wechat/pending") == 0 ||
              strncmp(path, "/api/im/tasks/", 14) == 0));
        if (!allowed_im_chat) {
            csilk_json_free(payload);
            csilk_json_error(
                c, CSILK_STATUS_UNAUTHORIZED, "IM chat token is only valid for IM chat endpoints");
            csilk_abort(c);
            return false;
        }
    }

    const csilk_json_t* sub_claim = csilk_json_get(payload, "sub");
    const csilk_json_t* v_claim = csilk_json_get(payload, "v");
    if (!sub_claim || !csilk_json_is_number(sub_claim) || !v_claim ||
        !csilk_json_is_number(v_claim)) {
        csilk_json_free(payload);
        if (is_mcp_path) {
            if (out_user_id) {
                *out_user_id = 0;
            }
            return true;
        }
        csilk_json_error(c, CSILK_STATUS_UNAUTHORIZED, "Invalid token claims");
        csilk_abort(c);
        return false;
    }

    int64_t user_id = csilk_json_as_int64(csilk_json_get(payload, "sub"), 0);
    int     jwt_v = (int)csilk_json_as_int64(csilk_json_get(payload, "v"), 0);
    if (user_id <= 0 || jwt_v < 0) {
        csilk_json_free(payload);
        if (is_mcp_path) {
            if (out_user_id) {
                *out_user_id = 0;
            }
            return true;
        }
        csilk_json_error(c, CSILK_STATUS_UNAUTHORIZED, "Invalid user in token claims");
        csilk_abort(c);
        return false;
    }

    /* Validate token version against DB / cache BEFORE context attachment */
    if (jwt_validate_version_num(user_id, jwt_v) != 0) {
        csilk_json_free(payload);
        if (is_mcp_path) {
            /* Token revoked/invalidated on /mcp: pass through unauthenticated without context payload */
            if (out_user_id) {
                *out_user_id = 0;
            }
            return true;
        }
        csilk_json_error(c, CSILK_STATUS_UNAUTHORIZED, "Token invalidated — please log in again");
        csilk_abort(c);
        return false;
    }

    /* All checks passed: attach payload to context for authenticated requests */
    csilk_ctx_set_ex(c, "jwt_payload", payload, (void (*)(void*))csilk_json_free);
    if (out_user_id) {
        *out_user_id = user_id;
    }
    return true;
}

/**
 * @brief JWT authentication middleware entry function
 *
 * @param[in,out] c HTTP context object pointer
 */
void
jwt_middleware_wrapper(csilk_ctx_t* c)
{
    if (jwt_authenticate_ctx(c, NULL)) {
        csilk_next(c);
    }
}

void
jwt_admin_middleware_wrapper(csilk_ctx_t* c)
{
    int64_t user_id = 0;
    if (!jwt_authenticate_ctx(c, &user_id)) {
        return;
    }
    if (user_id <= 0) {
        csilk_json_error(c, CSILK_STATUS_UNAUTHORIZED, "Authentication required");
        csilk_abort(c);
        return;
    }

    csilk_db_pool_t* pool = db_get_pool();
    csilk_json_t*    rows = csilk_db_query_param_json_typed(
        pool,
        "SELECT COALESCE(role, 'user') AS role FROM users WHERE id=? AND COALESCE(disabled, 0)=0",
        (const csilk_db_param_t[]){db_param_i64(user_id), csilk_db_params_end()});
    bool is_admin = false;
    if (rows && csilk_json_array_size(rows) > 0) {
        const char* role = csilk_json_get_string(csilk_json_array_get(rows, 0), "role");
        is_admin = (role && strcmp(role, "admin") == 0);
    }
    if (rows) {
        csilk_json_free(rows);
    }
    if (!is_admin) {
        csilk_json_error(c, CSILK_STATUS_FORBIDDEN, "Admin role required");
        csilk_abort(c);
        return;
    }

    csilk_next(c);
}

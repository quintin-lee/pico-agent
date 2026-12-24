/**
 * @file jwt.c
 * @brief JWT token generation and user info extraction utility implementation
 *
 * Implements HS256 / HMAC-SHA256 JWT signing and issuance,
 * plus non-destructive extraction of JWT user payload attributes from a request context.
 */

#include "jwt.h"
#include "infrastructure/config/secret.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/**
 * @brief Read the JWT secret (Secret Provider)
 *
 * @return const char* secret string pointer, or NULL if unset
 */
static const char*
jwt_secret(void)
{
    return config_secret_get("JWT_SECRET", NULL, 0);
}

/**
 * @brief Generate a JWT string carrying user identity and token version
 *
 * @param[in,out] c HTTP request context
 * @param[in] user_id user ID
 * @param[in] token_version token version
 *
 * @return char* generated JWT string, caller must free()
 */
char*
jwt_generate_token_with_ttl(csilk_ctx_t* c, int64_t user_id, int token_version, int expire_sec)
{
    csilk_json_t* payload = csilk_json_object();
    int64_t       now = (int64_t)time(NULL);
    int           ttl = expire_sec > 0 ? expire_sec : MF_JWT_DEFAULT_TTL_SEC;
    csilk_json_add_int(payload, "sub", user_id);
    csilk_json_add_int(payload, "iat", now);
    csilk_json_add_int(payload, "exp", now + ttl);
    csilk_json_add_int(payload, "v", token_version); /* The version number is used for bulk logout */

    const char* secret = jwt_secret();
    if (!secret) {
        fprintf(stderr, "FATAL: JWT secret not set\n");
        csilk_json_free(payload);
        return NULL;
    }
    char* token = csilk_jwt_generate(c, payload, secret);
    csilk_json_free(payload);
    return token;
}

char*
jwt_generate_token(csilk_ctx_t* c, int64_t user_id, int token_version)
{
    return jwt_generate_token_with_ttl(c, user_id, token_version, MF_JWT_DEFAULT_TTL_SEC);
}

char*
jwt_generate_temp_token(csilk_ctx_t* c, int64_t user_id, int token_version, int expire_sec)
{
    csilk_json_t* payload = csilk_json_object();
    int64_t       now = (int64_t)time(NULL);
    int           sec = expire_sec > 0 ? expire_sec : 300;
    csilk_json_add_int(payload, "sub", user_id);
    csilk_json_add_int(payload, "iat", now);
    csilk_json_add_int(payload, "exp", now + sec);
    csilk_json_add_int(payload, "v", token_version);
    csilk_json_add_string(payload, "type", "2fa_pending");

    const char* secret = jwt_secret();
    if (!secret) {
        fprintf(stderr, "FATAL: JWT secret not set\n");
        csilk_json_free(payload);
        return NULL;
    }
    char* token = csilk_jwt_generate(c, payload, secret);
    csilk_json_free(payload);
    return token;
}

/**
 * @brief Safely get the user ID from a context
 *
 * @param[in,out] c HTTP request context
 * @return int64_t user ID, or -1 on failure
 */
int64_t
jwt_get_user_id(csilk_ctx_t* c)
{
    /* Read the JWT payload pointer without consuming it - avoids invalidating subsequent verification */
    csilk_json_t* payload = (csilk_json_t*)csilk_get(c, "jwt_payload");
    if (!payload) {
        return -1;
    }

    int64_t uid = csilk_json_as_int64(csilk_json_get(payload, "sub"), 0);
    return uid <= 0 ? -1 : uid;
}

/**
 * @file cors_middleware.c
 * @brief Cross-Origin Resource Sharing (CORS) middleware and preflight request handling implementation
 *
 * Implements CORS header configuration, request Origin parsing and OPTIONS preflight response logic.
 */

#include "interfaces/http/middlewares/cors_middleware.h"
#include "infrastructure/config/secret.h"
#include <string.h>
#include <stdlib.h>

static const char* const MF_CORS_ALLOW_HEADERS =
    "Content-Type,Authorization,X-CSRF-Token,Idempotency-Key,If-Match,"
    "X-Enc-Version,X-Enc-Kid,X-Enc-Key,X-Enc-Ts,X-Enc-Nonce,X-Enc-Query,X-Enc-Orig-Type";

/**
 * @brief Global CORS middleware wrapper
 *
 * Checks environment config and request headers to dynamically build a csilk_cors_config_t and run CORS processing.
 *
 * @param[in,out] c HTTP request context
 */
void
cors_middleware_wrapper(csilk_ctx_t* c)
{
    csilk_cors_config_t cors = {0};
    const char*         origin = config_env_get("CORS_ORIGIN", NULL, 0, NULL);
    /* CORS_ORIGIN set -> whitelist mode, echo the configured origin and allow credentials.
       Unset -> return "*" and disallow credentials (spec forbids * with credentials:true).
       Never echo the request Origin when unset - that would open credentialed cross-origin access to arbitrary sites. */
    if (origin && origin[0]) {
        cors.allow_origin = origin;
        cors.allow_credentials = 1;
    } else {
        cors.allow_origin = "*";
        cors.allow_credentials = 0;
    }
    cors.allow_methods = "GET,POST,PUT,DELETE,OPTIONS";
    cors.allow_headers = MF_CORS_ALLOW_HEADERS;
    csilk_ctx_set_header(c, "Access-Control-Expose-Headers", "X-Enc-Version,X-Enc-Orig-Type");
    csilk_cors_middleware(c, &cors);
}

/**
 * @brief Explicit OPTIONS preflight request handler
 *
 * Used for OPTIONS route nodes explicitly registered in routes to complete the cross-origin handshake.
 *
 * @param[in,out] c HTTP request context
 */
void
cors_preflight_handler(csilk_ctx_t* c)
{
    csilk_cors_config_t cors = {0};
    const char*         origin = config_env_get("CORS_ORIGIN", NULL, 0, NULL);
    /* Same semantics as cors_middleware_wrapper: do not echo the request Origin when CORS_ORIGIN is unset. */
    if (origin && origin[0]) {
        cors.allow_origin = origin;
        cors.allow_credentials = 1;
    } else {
        cors.allow_origin = "*";
        cors.allow_credentials = 0;
    }
    cors.allow_methods = "GET,POST,PUT,DELETE,OPTIONS";
    cors.allow_headers = MF_CORS_ALLOW_HEADERS;
    csilk_ctx_set_header(c, "Access-Control-Expose-Headers", "X-Enc-Version,X-Enc-Orig-Type");
    csilk_cors_middleware(c, &cors);
}

/**
 * @file security_headers_middleware.c
 * @brief HTTP base security response header injection middleware implementation
 *
 * Implements uniform writing of X-Frame-Options, X-Content-Type-Options and Referrer-Policy in response headers.
 */

#include "interfaces/http/middlewares/security_headers_middleware.h"
#include "csilk/core/ctx/response.h"

/**
 * @brief Set global HTTP base security response headers
 *
 * Registered as global middleware via csilk_app_use(), adding to every response:
 *   - X-Frame-Options: DENY          - prevents clickjacking
 *   - X-Content-Type-Options: nosniff - prevents MIME-type confusion sniffing
 *   - Referrer-Policy: strict-origin-when-cross-origin
 *
 * Note: Strict-Transport-Security (HSTS) is not configured here because dev environments may run plain HTTP;
 * production should configure HSTS uniformly at the front reverse proxy (e.g. Nginx).
 *
 * @param[in,out] c HTTP request context
 */
void
security_headers_middleware(csilk_ctx_t* c)
{
    csilk_ctx_set_header(c, "X-Frame-Options", "DENY");
    csilk_ctx_set_header(c, "X-Content-Type-Options", "nosniff");
    csilk_ctx_set_header(c, "Referrer-Policy", "strict-origin-when-cross-origin");
    csilk_next(c);
}

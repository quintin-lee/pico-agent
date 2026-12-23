#pragma once

/**
 * @file security_headers_middleware.h
 * @brief HTTP base security response header injection middleware interface
 *
 * Automatically injects standard security response headers into all HTTP responses from the server,
 * including clickjacking defense, MIME confusion defense and cross-origin referrer policy configuration.
 */

#include "csilk/csilk.h"

/**
 * @brief Security response header middleware handler
 *
 * Globally applied to all HTTP requests, automatically attaching these security headers to responses:
 * - X-Frame-Options: DENY (forbid embedding the page in frame/iframe/object to prevent clickjacking)
 * - X-Content-Type-Options: nosniff (forbid browser MIME-type sniffing)
 * - Referrer-Policy: strict-origin-when-cross-origin (full URL for same-origin, origin only for cross-origin)
 *
 * @param[in,out] c csilk HTTP context pointer, must not be NULL
 *
 * @note Thread safety: thread-safe.
 */
void security_headers_middleware(csilk_ctx_t* c);

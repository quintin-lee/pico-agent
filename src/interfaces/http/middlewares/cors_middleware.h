#pragma once

/**
 * @file cors_middleware.h
 * @brief Cross-Origin Resource Sharing (CORS) middleware and preflight request handling interface
 *
 * Provides automatic injection of standard CORS response headers and independent OPTIONS preflight handling,
 * supporting dynamic configuration of allowed Origins and credential policy via environment variables.
 */

#include "csilk/csilk.h"

/**
 * @brief Global CORS middleware wrapper
 *
 * Intercepts incoming HTTP requests and dynamically configures Access-Control-Allow-* headers based on
 * PICO_AGENT_CORS_ORIGIN or the request's Origin header, then invokes the underlying csilk CORS pipeline.
 *
 * @param[in,out] c csilk HTTP context pointer, must not be NULL
 *
 * @note Environment variables:
 *   - PICO_AGENT_CORS_ORIGIN: if set and non-empty, allow only this origin with credentials (Allow-Credentials: true);
 *     if unset, default to reflecting the request Origin header or falling back to "*", also enabling credentials to
 *     support cookie-carrying axios requests from mobile apps (cross-origin origins like https://localhost).
 * @note Allowed HTTP methods: GET, POST, PUT, DELETE, OPTIONS.
 * @note Allowed HTTP headers: Content-Type, Authorization, X-CSRF-Token, etc.
 * @note Thread safety: thread-safe; reads only environment variables and request context.
 */
void cors_middleware_wrapper(csilk_ctx_t* c);

/**
 * @brief CORS OPTIONS preflight request handler
 *
 * Specifically responds to HTTP OPTIONS preflight requests by setting CORS headers and completing the request lifecycle.
 *
 * @param[in,out] c csilk HTTP context pointer, must not be NULL
 *
 * @note Thread safety: thread-safe.
 */
void cors_preflight_handler(csilk_ctx_t* c);

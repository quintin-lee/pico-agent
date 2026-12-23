#pragma once

/**
 * @file rate_limit.h
 * @brief Rate limiting middleware interface for sensitive authentication endpoints
 *
 * Provides in-memory sliding-window ring-buffer access frequency control for critical auth write endpoints
 * (login, register, system initial setup, 2FA verification, etc.) to prevent brute force and DoS attacks.
 */

#include "csilk/csilk.h"

/**
 * @brief Rate limiting middleware handler for sensitive auth endpoints
 *
 * Intercepts requests and applies a sliding window limit to the following paths:
 *   - /api/auth/login
 *   - /api/auth/register
 *   - /api/system/setup
 *   - /api/auth/2fa/verify-login
 *
 * Limits:
 *   - Window size: 60 seconds (RATE_LIMIT_WINDOW_SEC)
 *   - Maximum allowed requests: 10 (RATE_LIMIT_MAX_REQS)
 *   - Dimension: client IP + request path combined
 *
 * On exceeding the limit returns HTTP 429 Too Many Requests with body error code 1004 and "Retry-After: 60" header.
 *
 * @param[in,out] c csilk HTTP context pointer, must not be NULL
 *
 * @note Thread safety: uses pthread_mutex_t internally to protect the ring buffer, thread-safe.
 */
void rate_limit_auth_middleware(csilk_ctx_t* c);

/**
 * @brief Per-user rate limiting middleware for the /mcp endpoint
 *
 * Intercepts POST /mcp (streamable-HTTP JSON-RPC endpoint) and applies an independent sliding window
 * limit by user_id (from JWT; this middleware is registered after the JWT group) to prevent a single user
 * from hammering tools/call to trigger built-in write operations. Completely isolated from
 * rate_limit_auth_middleware (IP+path): independent ring buffer, mutex and limit (120 req/min).
 *
 * On exceeding the limit returns HTTP 429 + a JSON-RPC error frame ({"jsonrpc","id":0,"error":{code:-32005,...}})
 * and a "Retry-After: 60" header.
 *
 * @param[in,out] c csilk HTTP context pointer, must not be NULL
 *
 * @note Thread safety: uses pthread_mutex_t internally to protect the ring buffer, thread-safe.
 */
void mcp_rate_limit_middleware(csilk_ctx_t* c);

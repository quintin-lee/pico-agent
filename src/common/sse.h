#pragma once

/**
 * @file sse.h
 * @brief pico-agent SSE streaming response wrapper (preserves CORS and security middleware headers)
 *
 * Native csilk_sse_init() writes hardcoded headers directly to the socket, bypassing and dropping
 * headers injected by the CORS / Security Headers middleware in c->response.headers, causing mobile
 * Capacitor WebView or cross-origin browser SSE calls to be blocked by CORS policy.
 * This module implements chunked streaming SSE on top of csilk_response_write() / csilk_response_end(),
 * ensuring all configured response headers are carried and a proper terminal chunk is emitted after the stream.
 */

#include "csilk/csilk.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize an SSE streaming response (HTTP 200 + text/event-stream + all middleware headers)
 * @param[in,out] c request context
 * @return >0 ready, 0 backpressure triggered, <0 send failure or invalid context
 */
int mf_sse_init(csilk_ctx_t* c);

/**
 * @brief Send a single SSE event or heartbeat comment frame
 * @param[in,out] c     request context
 * @param[in]     event event name (NULL with data == NULL sends a heartbeat comment)
 * @param[in]     data  event payload string
 * @return 1 normal, 0 backpressure, <0 send failure / connection closed
 */
int mf_sse_send(csilk_ctx_t* c, const char* event, const char* data);

/**
 * @brief Finish an SSE chunked response and release connection state
 * @param[in,out] c request context
 */
void mf_sse_end(csilk_ctx_t* c);

#ifdef __cplusplus
}
#endif

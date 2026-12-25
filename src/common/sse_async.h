#pragma once

/**
 * @file sse_async.h
 * @brief AI SSE streaming response worker thread pool and csilk event loop async bridge layer
 *
 * Offloads time-consuming AI multi-turn inference, tool execution and blocking waits (e.g. Vision / MCP / summary)
 * from the csilk I/O event loop thread to an independent worker thread pool; workers lock the connection lifetime via
 * csilk_ctx_acquire_async() and serialize each SSE frame and the stream-end action back to the owning worker event
 * loop thread via csilk_dispatch() for safe writing (including encrypted envelopes and backpressure control).
 */

#include "csilk/csilk.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Async SSE worker function signature (runs on a worker pool thread; c is only for bound mf_sse_* routes) */
typedef void (*mf_sse_async_fn_t)(csilk_ctx_t* c, void* arg);

/** Async SSE job parameter cleanup function (called on worker teardown or submission failure) */
typedef void (*mf_sse_async_cleanup_fn_t)(void* arg);

/**
 * @brief Initialize the AI SSE async worker thread pool
 * @param num_threads number of worker threads (<=0 reads PICO_AGENT_AI_SSE_WORKERS, range 2..32, default 8)
 * @return 0 on success, -1 on failure
 */
int mf_sse_async_pool_init(int num_threads);

/**
 * @brief Register a csilk_server STOP lifecycle hook to close the cross-thread dispatch gate before event loop shutdown
 */
void mf_sse_async_attach_server(csilk_server_t* server);

/**
 * @brief Notify all in-flight AI SSE streams to enter cooperative cancellation immediately (may be called from a signal shutdown thread)
 */
void mf_sse_async_request_stop(void);

/**
 * @brief Close the gate and wait for all AI SSE pool workers to exit safely (must be called before releasing app/db)
 */
void mf_sse_async_pool_shutdown(void);

/**
 * @brief Query whether shutdown is in progress (worker loops can abort waits early accordingly)
 */
bool mf_sse_async_is_stopping(void);

/**
 * @brief Query whether the AI SSE async worker pool is ready
 */
bool mf_sse_async_is_available(void);

/**
 * @brief Offload an SSE handler to the async worker thread pool
 *
 * Must be called on the owning I/O event loop thread, typically right after mf_sse_init(c).
 * - If the pool is uninitialized (e.g. a standalone unit test calling the handler directly), returns 1
 *   (caller should fall back to synchronous execution and does not transfer arg ownership);
 * - If the service is shutting down, returns -1 (arg ownership not taken; caller must clean up and end SSE);
 * - If successfully enqueued, takes ownership of arg and the worker frees it, returns 0.
 */
int mf_sse_async_submit(csilk_ctx_t*               c,
                        mf_sse_async_fn_t          fn,
                        void*                      arg,
                        mf_sse_async_cleanup_fn_t  cleanup);

/* ---- Thread-local transparent bridge interfaces for common/sse.c ---- */

/** Opaque handle used to propagate the active async SSE channel to child worker threads */
typedef struct mf_sse_async_channel_s mf_sse_async_handle_t;

/** Check whether the current calling thread is bound to the async SSE channel pointing to c */
bool mf_sse_async_is_bound(csilk_ctx_t* c);

/** Retain and return the current thread's async SSE channel handle (NULL when unbound) */
mf_sse_async_handle_t* mf_sse_async_capture_current(void);

/** Bind a retained handle to the current thread, returning the previously bound handle */
mf_sse_async_handle_t* mf_sse_async_bind_current(mf_sse_async_handle_t* h);

/** Restore the previous handle and release the retained handle acquired by capture_current */
void mf_sse_async_unbind_current(mf_sse_async_handle_t* h, mf_sse_async_handle_t* prev);

/** Query whether the current thread's bound async SSE channel is disconnected or shutting down (false when unbound) */
bool mf_sse_async_current_is_closed(void);

/** Send an SSE event from a worker thread with backpressure + csilk_dispatch (NULL/NULL for keepalive) */
int mf_sse_async_send(csilk_ctx_t* c, const char* event, const char* data);

/** Deliver a terminal end event from a worker thread and complete csilk_response_end + lease release on the owning event loop thread */
void mf_sse_async_end(csilk_ctx_t* c);

#ifdef __cplusplus
}
#endif

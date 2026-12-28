/* Internal symbols shared between sse_async.c and sse_async_frames.c.
 * Not part of the public module API; include only from sse_async internal units. */
#pragma once
#include "common/sse_async.h"
#include "csilk/core/ctx/context.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MF_SSE_MAX_INFLIGHT_FRAMES 256
#define MF_SSE_BP_LOW_WATER        128
#define MF_SSE_BP_WAIT_TIMEOUT_SEC 5

typedef struct mf_sse_async_channel_s {
    csilk_async_token_t token;
    _Atomic int         in_flight_frames;
    _Atomic bool        closed;
    _Atomic bool        ended;
    _Atomic bool        token_released;
    _Atomic int         ref_count;
} mf_sse_async_channel_t;

/* Serialized under s_dispatch_lock; safe to use without the lock afterwards. */
extern pthread_mutex_t s_dispatch_lock;
extern atomic_bool     s_stopping;
extern atomic_bool     s_loop_alive;

/* Worker job payload is only used inside sse_async_frames.c. */
typedef struct {
    mf_sse_async_channel_t*   ch;
    mf_sse_async_fn_t         fn;
    void*                     arg;
    mf_sse_async_cleanup_fn_t cleanup;
} mf_sse_async_job_t;

void sse_async_ch_retain(mf_sse_async_channel_t* ch);
void sse_async_ch_release(mf_sse_async_channel_t* ch);
void sse_async_bp_wake_all(void);

/* Deliver one queued frame on the owning event loop thread; frees the frame
 * and releases the channel reference exactly once. */
void sse_async_dispatch_frame(void* raw);

/* Thread-local bound-channel accessors defined in sse_async_frames.c. */
mf_sse_async_channel_t* mf_sse_async_current_channel(void);
void                    mf_sse_async_set_current_channel(mf_sse_async_channel_t* ch);

#ifdef __cplusplus
}
#endif
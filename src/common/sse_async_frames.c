/**
 * @file sse_async_frames.c
 * @brief Async SSE frame/job data plane: event-loop frame dispatch, worker job entry,
 *        and terminal end-frame delivery. Split from sse_async.c (control plane).
 */
#include "common/sse_async_priv.h"
#include "common/sse.h"
#include "common/worker_pool.h"
#include "csilk/core/ctx/response.h"
#include <pthread.h>
#include <stdlib.h>

static pthread_mutex_t s_bp_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_bp_cond = PTHREAD_COND_INITIALIZER;

/* Shared internal payload types (frame used by the control plane in sse_async.c). */
typedef struct {
    mf_sse_async_channel_t* ch;
    char*                   event;
    char*                   data;
    bool                    is_end;
} mf_sse_async_frame_t;

/* Bound channel of the current worker thread; owned by sse_async.c. */
_Thread_local mf_sse_async_channel_t* tl_sse_channel = NULL;
mf_sse_async_channel_t* mf_sse_async_current_channel(void)
{
    return tl_sse_channel;
}
void mf_sse_async_set_current_channel(mf_sse_async_channel_t* ch)
{
    tl_sse_channel = ch;
}

void
sse_async_ch_retain(mf_sse_async_channel_t* ch)
{
    if (ch) {
        atomic_fetch_add_explicit(&ch->ref_count, 1, memory_order_acq_rel);
    }
}

void
sse_async_ch_release(mf_sse_async_channel_t* ch)
{
    if (!ch) {
        return;
    }
    if (atomic_fetch_sub_explicit(&ch->ref_count, 1, memory_order_acq_rel) == 1) {
        if (!atomic_exchange_explicit(&ch->token_released, true, memory_order_acq_rel)) {
            csilk_ctx_release_async(&ch->token);
        }
        free(ch);
    }
}

void
sse_async_bp_wake_all(void)
{
    pthread_mutex_lock(&s_bp_lock);
    pthread_cond_broadcast(&s_bp_cond);
    pthread_mutex_unlock(&s_bp_lock);
}

/* Runs on the owning csilk worker event loop thread */
void
sse_async_dispatch_frame(void* raw)
{
    mf_sse_async_frame_t* frame = (mf_sse_async_frame_t*)raw;
    if (!frame || !frame->ch) {
        free(frame);
        return;
    }

    mf_sse_async_channel_t* ch = frame->ch;
    bool                    closed_now = false;

    if (!frame->is_end) {
        if (csilk_async_token_validate(&ch->token)) {
            if (mf_sse_send(ch->token.ctx, frame->event, frame->data) < 0) {
                closed_now = true;
            }
        } else {
            closed_now = true;
        }
    } else {
        if (csilk_async_token_validate(&ch->token)) {
            csilk_response_end(ch->token.ctx);
        }
        closed_now = true;
    }

    int prev = atomic_fetch_sub_explicit(&ch->in_flight_frames, 1, memory_order_acq_rel);
    if (closed_now) {
        atomic_store_explicit(&ch->closed, true, memory_order_release);
    }
    if (closed_now || prev <= MF_SSE_BP_LOW_WATER + 1) {
        sse_async_bp_wake_all();
    }

    free(frame->event);
    free(frame->data);
    free(frame);
    sse_async_ch_release(ch);
}

void
sse_async_worker_entry(void* raw)
{
    mf_sse_async_job_t* job = (mf_sse_async_job_t*)raw;
    if (!job) {
        return;
    }

    mf_sse_async_channel_t* ch = job->ch;
    tl_sse_channel = ch;
    if (job->fn) {
        job->fn(ch->token.ctx, job->arg);
    }
    mf_sse_async_end(ch->token.ctx);
    tl_sse_channel = NULL;

    if (job->cleanup) {
        job->cleanup(job->arg);
    }
    free(job);
    sse_async_ch_release(ch);
}

static void
release_channel_on_end_abort(mf_sse_async_channel_t* ch)
{
    atomic_store_explicit(&ch->closed, true, memory_order_release);
    sse_async_bp_wake_all();
}

void
mf_sse_async_end(csilk_ctx_t* c)
{
    if (!mf_sse_async_is_bound(c)) {
        return;
    }
    mf_sse_async_channel_t* ch = tl_sse_channel;
    if (atomic_exchange_explicit(&ch->ended, true, memory_order_acq_rel)) {
        return;
    }

    mf_sse_async_frame_t* frame = (mf_sse_async_frame_t*)calloc(1, sizeof(*frame));
    if (!frame) {
        release_channel_on_end_abort(ch);
        return;
    }

    pthread_mutex_lock(&s_dispatch_lock);
    if (!atomic_load_explicit(&s_loop_alive, memory_order_acquire)) {
        pthread_mutex_unlock(&s_dispatch_lock);
        free(frame);
        release_channel_on_end_abort(ch);
        return;
    }
    frame->ch = ch;
    frame->is_end = true;
    sse_async_ch_retain(ch);
    atomic_fetch_add_explicit(&ch->in_flight_frames, 1, memory_order_acq_rel);
    if (csilk_dispatch_try(ch->token.ctx, sse_async_dispatch_frame, frame) != 0) {
        atomic_fetch_sub_explicit(&ch->in_flight_frames, 1, memory_order_acq_rel);
        pthread_mutex_unlock(&s_dispatch_lock);
        free(frame);
        release_channel_on_end_abort(ch);
        sse_async_ch_release(ch);
        return;
    }
    pthread_mutex_unlock(&s_dispatch_lock);
}
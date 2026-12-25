#include "common/sse_async.h"
#include "common/sse.h"
#include "common/worker_pool.h"
#include "csilk/core/config/hooks.h"
#include "csilk/core/ctx/context.h"
#include "csilk/core/ctx/response.h"
#include "csilk/core/log.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MF_SSE_MAX_INFLIGHT_FRAMES 256
#define MF_SSE_BP_LOW_WATER        128
#define MF_SSE_BP_WAIT_TIMEOUT_SEC 5

struct mf_sse_async_channel_s {
    csilk_async_token_t token;
    _Atomic int         in_flight_frames;
    _Atomic bool        closed;
    _Atomic bool        ended;
    _Atomic bool        token_released;
    _Atomic int         ref_count;
};
typedef struct mf_sse_async_channel_s mf_sse_async_channel_t;

typedef struct {
    mf_sse_async_channel_t* ch;
    char*                   event;
    char*                   data;
    bool                    is_end;
} mf_sse_async_frame_t;

typedef struct {
    mf_sse_async_channel_t*   ch;
    mf_sse_async_fn_t         fn;
    void*                     arg;
    mf_sse_async_cleanup_fn_t cleanup;
} mf_sse_async_job_t;

static scheduler_worker_pool_t* s_sse_pool = NULL;
static pthread_mutex_t          s_dispatch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t          s_bp_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t           s_bp_cond = PTHREAD_COND_INITIALIZER;
static atomic_bool              s_stopping = false;
static atomic_bool              s_loop_alive = false;

static _Thread_local mf_sse_async_channel_t* tl_sse_channel = NULL;

static void
ch_retain(mf_sse_async_channel_t* ch)
{
    if (ch) {
        atomic_fetch_add_explicit(&ch->ref_count, 1, memory_order_acq_rel);
    }
}

static void
ch_release(mf_sse_async_channel_t* ch)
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

static void
bp_wake_all(void)
{
    pthread_mutex_lock(&s_bp_lock);
    pthread_cond_broadcast(&s_bp_cond);
    pthread_mutex_unlock(&s_bp_lock);
}

static void
on_server_stop_sse_gate(csilk_server_t* server)
{
    (void)server;
    pthread_mutex_lock(&s_dispatch_lock);
    atomic_store_explicit(&s_loop_alive, false, memory_order_release);
    atomic_store_explicit(&s_stopping, true, memory_order_release);
    pthread_mutex_unlock(&s_dispatch_lock);
    bp_wake_all();
}

static int
resolve_worker_count(int requested)
{
    int threads = requested;
    if (threads <= 0) {
        const char* env_v = getenv("PICO_AGENT_AI_SSE_WORKERS");
        if (env_v && env_v[0]) {
            threads = atoi(env_v);
        }
    }
    if (threads <= 0) {
        threads = 8;
    }
    if (threads < 2) {
        threads = 2;
    } else if (threads > 32) {
        threads = 32;
    }
    return threads;
}

int
mf_sse_async_pool_init(int num_threads)
{
    pthread_mutex_lock(&s_dispatch_lock);
    if (s_sse_pool) {
        atomic_store_explicit(&s_stopping, false, memory_order_release);
        atomic_store_explicit(&s_loop_alive, true, memory_order_release);
        pthread_mutex_unlock(&s_dispatch_lock);
        return 0;
    }
    int threads = resolve_worker_count(num_threads);
    atomic_store_explicit(&s_stopping, false, memory_order_release);
    atomic_store_explicit(&s_loop_alive, true, memory_order_release);
    scheduler_worker_pool_t* created = scheduler_worker_pool_create(threads);
    if (!created) {
        atomic_store_explicit(&s_loop_alive, false, memory_order_release);
        pthread_mutex_unlock(&s_dispatch_lock);
        return -1;
    }
    s_sse_pool = created;
    pthread_mutex_unlock(&s_dispatch_lock);
    return 0;
}

void
mf_sse_async_attach_server(csilk_server_t* server)
{
    if (!server) {
        return;
    }
    pthread_mutex_lock(&s_dispatch_lock);
    atomic_store_explicit(&s_loop_alive, true, memory_order_release);
    pthread_mutex_unlock(&s_dispatch_lock);
    union {
        csilk_server_hook_handler_t fn;
        void*                       ptr;
    } hook = {.fn = on_server_stop_sse_gate};
    csilk_server_add_hook(server, CSILK_HOOK_SERVER_STOP, hook.ptr);
}

void
mf_sse_async_request_stop(void)
{
    atomic_store_explicit(&s_stopping, true, memory_order_release);
    bp_wake_all();
}

void
mf_sse_async_pool_shutdown(void)
{
    pthread_mutex_lock(&s_dispatch_lock);
    atomic_store_explicit(&s_stopping, true, memory_order_release);
    atomic_store_explicit(&s_loop_alive, false, memory_order_release);
    scheduler_worker_pool_t* pool = s_sse_pool;
    s_sse_pool = NULL;
    pthread_mutex_unlock(&s_dispatch_lock);
    bp_wake_all();
    if (pool) {
        scheduler_worker_pool_destroy(pool);
    }
}

bool
mf_sse_async_is_stopping(void)
{
    return atomic_load_explicit(&s_stopping, memory_order_acquire) ||
           !atomic_load_explicit(&s_loop_alive, memory_order_acquire);
}

bool
mf_sse_async_is_available(void)
{
    pthread_mutex_lock(&s_dispatch_lock);
    bool ready = (s_sse_pool != NULL) && !atomic_load_explicit(&s_stopping, memory_order_acquire) &&
                 atomic_load_explicit(&s_loop_alive, memory_order_acquire);
    pthread_mutex_unlock(&s_dispatch_lock);
    return ready;
}

/* Runs on the owning csilk worker event loop thread */
static void
on_sse_dispatch_frame(void* raw)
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
        bp_wake_all();
    }

    free(frame->event);
    free(frame->data);
    free(frame);
    ch_release(ch);
}

static void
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
    ch_release(ch);
}

int
mf_sse_async_submit(csilk_ctx_t*              c,
                    mf_sse_async_fn_t         fn,
                    void*                     arg,
                    mf_sse_async_cleanup_fn_t cleanup)
{
    if (!c || !fn) {
        return -1;
    }

    pthread_mutex_lock(&s_dispatch_lock);
    scheduler_worker_pool_t* pool = s_sse_pool;
    if (!pool) {
        pthread_mutex_unlock(&s_dispatch_lock);
        return 1; /* Async pool not enabled, falling back to synchronous path */
    }
    if (atomic_load_explicit(&s_stopping, memory_order_acquire) ||
        !atomic_load_explicit(&s_loop_alive, memory_order_acquire)) {
        pthread_mutex_unlock(&s_dispatch_lock);
        return -1;
    }

    mf_sse_async_channel_t* ch = (mf_sse_async_channel_t*)calloc(1, sizeof(*ch));
    mf_sse_async_job_t*     job = (mf_sse_async_job_t*)calloc(1, sizeof(*job));
    if (!ch || !job) {
        pthread_mutex_unlock(&s_dispatch_lock);
        free(ch);
        free(job);
        return -1;
    }

    atomic_init(&ch->in_flight_frames, 0);
    atomic_init(&ch->closed, false);
    atomic_init(&ch->ended, false);
    atomic_init(&ch->token_released, false);
    atomic_init(&ch->ref_count, 1);

    /* Lock async response mode and connection lease on the event loop thread to prevent reclamation after handler returns */
    csilk_ctx_set_async(c, 1);
    ch->token = csilk_ctx_acquire_async(c);

    job->ch = ch;
    job->fn = fn;
    job->arg = arg;
    job->cleanup = cleanup;

    int sub_rc = scheduler_worker_pool_submit(pool, sse_async_worker_entry, job);
    if (sub_rc != 0) {
        csilk_async_token_t tok = ch->token;
        csilk_ctx_set_async(c, 0);
        pthread_mutex_unlock(&s_dispatch_lock);
        CSILK_LOG_W("mf_sse_async_submit: worker pool submit failed rc=%d", sub_rc);
        csilk_ctx_release_async(&tok);
        free(job);
        free(ch);
        return -1;
    }

    pthread_mutex_unlock(&s_dispatch_lock);
    return 0;
}

bool
mf_sse_async_is_bound(csilk_ctx_t* c)
{
    return c && tl_sse_channel && tl_sse_channel->token.ctx == c;
}

mf_sse_async_handle_t*
mf_sse_async_capture_current(void)
{
    if (!tl_sse_channel) {
        return NULL;
    }
    ch_retain(tl_sse_channel);
    return tl_sse_channel;
}

mf_sse_async_handle_t*
mf_sse_async_bind_current(mf_sse_async_handle_t* h)
{
    mf_sse_async_channel_t* prev = tl_sse_channel;
    tl_sse_channel = h;
    return prev;
}

void
mf_sse_async_unbind_current(mf_sse_async_handle_t* h, mf_sse_async_handle_t* prev)
{
    tl_sse_channel = prev;
    if (h) {
        ch_release(h);
    }
}

static bool
channel_should_abort(mf_sse_async_channel_t* ch)
{
    if (!ch || atomic_load_explicit(&ch->closed, memory_order_acquire) ||
        atomic_load_explicit(&ch->ended, memory_order_acquire) || mf_sse_async_is_stopping()) {
        return true;
    }
    return !csilk_async_token_validate(&ch->token);
}

bool
mf_sse_async_current_is_closed(void)
{
    if (!tl_sse_channel) {
        return false;
    }
    return channel_should_abort(tl_sse_channel);
}

int
mf_sse_async_send(csilk_ctx_t* c, const char* event, const char* data)
{
    if (!mf_sse_async_is_bound(c)) {
        return -1;
    }
    mf_sse_async_channel_t* ch = tl_sse_channel;
    if (channel_should_abort(ch)) {
        return -1;
    }

    if (atomic_load_explicit(&ch->in_flight_frames, memory_order_acquire) >=
        MF_SSE_MAX_INFLIGHT_FRAMES) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += MF_SSE_BP_WAIT_TIMEOUT_SEC;

        pthread_mutex_lock(&s_bp_lock);
        while (atomic_load_explicit(&ch->in_flight_frames, memory_order_acquire) >=
               MF_SSE_MAX_INFLIGHT_FRAMES) {
            if (channel_should_abort(ch)) {
                pthread_mutex_unlock(&s_bp_lock);
                return -1;
            }
            int wrc = pthread_cond_timedwait(&s_bp_cond, &s_bp_lock, &deadline);
            if (wrc == ETIMEDOUT) {
                pthread_mutex_unlock(&s_bp_lock);
                return -1;
            }
        }
        pthread_mutex_unlock(&s_bp_lock);
    }

    if (channel_should_abort(ch)) {
        return -1;
    }

    mf_sse_async_frame_t* frame = (mf_sse_async_frame_t*)calloc(1, sizeof(*frame));
    if (!frame) {
        return -1;
    }
    if (event) {
        frame->event = strdup(event);
        if (!frame->event) {
            free(frame);
            return -1;
        }
    }
    if (data) {
        frame->data = strdup(data);
        if (!frame->data) {
            free(frame->event);
            free(frame);
            return -1;
        }
    }

    pthread_mutex_lock(&s_dispatch_lock);
    if (!atomic_load_explicit(&s_loop_alive, memory_order_acquire) || channel_should_abort(ch)) {
        pthread_mutex_unlock(&s_dispatch_lock);
        free(frame->event);
        free(frame->data);
        free(frame);
        return -1;
    }
    frame->ch = ch;
    frame->is_end = false;
    ch_retain(ch);
    atomic_fetch_add_explicit(&ch->in_flight_frames, 1, memory_order_acq_rel);
    if (csilk_dispatch_try(ch->token.ctx, on_sse_dispatch_frame, frame) != 0) {
        atomic_fetch_sub_explicit(&ch->in_flight_frames, 1, memory_order_acq_rel);
        atomic_store_explicit(&ch->closed, true, memory_order_release);
        pthread_mutex_unlock(&s_dispatch_lock);
        bp_wake_all();
        free(frame->event);
        free(frame->data);
        free(frame);
        ch_release(ch);
        return -1;
    }
    pthread_mutex_unlock(&s_dispatch_lock);
    return 1;
}

static void
release_channel_on_end_abort(mf_sse_async_channel_t* ch)
{
    atomic_store_explicit(&ch->closed, true, memory_order_release);
    bp_wake_all();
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
    ch_retain(ch);
    atomic_fetch_add_explicit(&ch->in_flight_frames, 1, memory_order_acq_rel);
    if (csilk_dispatch_try(ch->token.ctx, on_sse_dispatch_frame, frame) != 0) {
        atomic_fetch_sub_explicit(&ch->in_flight_frames, 1, memory_order_acq_rel);
        pthread_mutex_unlock(&s_dispatch_lock);
        free(frame);
        release_channel_on_end_abort(ch);
        ch_release(ch);
        return;
    }
    pthread_mutex_unlock(&s_dispatch_lock);
}

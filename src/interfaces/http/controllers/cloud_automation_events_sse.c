/**
 * @file cloud_automation_events_sse.c
 * @brief SSE run-event stream handler for cloud automations.
 *
 * Bridges the process-local automation event bus (cloud_automation_events.h)
 * to an SSE response. The scheduler ticker runs on a background thread with no
 * HTTP context, so run outcomes are published to the bus; this handler
 * subscribes the current user and forwards events as SSE frames through the
 * async SSE worker pool (mf_sse_async_submit), which holds the connection
 * lease and marshals frames back to the owning event loop thread.
 *
 * Extracted from cloud_automation_controller.c to keep both translation units
 * under the file-size threshold.
 */
#include "interfaces/http/controllers/cloud_automation_events_sse.h"

#include "application/automation/cloud_automation_events.h"
#include "common/ctx.h"
#include "common/response.h"
#include "common/sse.h"
#include "common/sse_async.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>

/**
 * Worker-side state for one event stream. The handler offloads to an async SSE
 * worker (mf_sse_async_submit) which holds the connection lease; this struct
 * carries the bus subscription, the request ctx (for bus-callback frames) and
 * the stop flag shared with the worker loop.
 */
typedef struct {
    int64_t                    user_id;
    csilk_ctx_t*               c;
    cloud_automation_sub_id_t  sub;
    _Atomic bool               stopping;
} cae_stream_t;

/**
 * Bus callback → SSE frame via the bound async channel. Invoked on the
 * publishing (scheduler) thread while the stream worker holds the channel
 * lease; mf_sse_send marshals the frame back to the owning event loop thread.
 */
static void
cae_sse_on_event(int64_t user_id, const char* topic, const char* data_json, void* udata)
{
    (void)user_id;
    cae_stream_t* st = (cae_stream_t*)udata;
    if (!st || !st->c || !topic || atomic_load_explicit(&st->stopping, memory_order_acquire)) {
        return;
    }
    (void)mf_sse_send(st->c, topic, (data_json && data_json[0]) ? data_json : "{}");
}

/** Async worker body: subscribe, stream events + heartbeats until stopped. */
static void
cae_sse_worker(csilk_ctx_t* c, void* raw)
{
    cae_stream_t* st = (cae_stream_t*)raw;
    if (!st) {
        return;
    }
    st->c = c;
    st->sub = cloud_automation_events_subscribe(st->user_id, cae_sse_on_event, st);
    if (st->sub == 0) {
        return; /* bus full: end the stream immediately */
    }
    while (!atomic_load_explicit(&st->stopping, memory_order_acquire) &&
           !mf_sse_async_current_is_closed() &&
           !mf_sse_async_is_stopping()) {
        struct timespec ts = {.tv_sec = 2, .tv_nsec = 0};
        nanosleep(&ts, NULL);
        /* Keepalive comment frame; also a disconnect probe. */
        if (mf_sse_send(c, NULL, NULL) < 0) {
            break;
        }
    }
    cloud_automation_events_unsubscribe(st->sub);
    st->sub = 0;
}

static void
cae_sse_cleanup(void* raw)
{
    cae_stream_t* st = (cae_stream_t*)raw;
    if (!st) {
        return;
    }
    atomic_store_explicit(&st->stopping, true, memory_order_release);
    free(st);
}

void
api_cloud_automations_events_sse(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    /* mf_sse_init returns >0 on success (1 when already bound to an async
     * channel, or the chunked-write result) and <0 only on a real failure;
     * existing callers (chat / workflow / sse bridge) ignore the value, so we
     * must not treat a positive return as an error. */
    int sse_rc = mf_sse_init(c);
    if (sse_rc < 0) {
        respond_error(c, 500, "Failed to open event stream");
        return;
    }
    cae_stream_t* st = calloc(1, sizeof(*st));
    if (!st) {
        mf_sse_end(c);
        respond_error(c, 500, "Out of memory");
        return;
    }
    st->user_id = user_id;
    int sub_rc = mf_sse_async_submit(c, cae_sse_worker, st, cae_sse_cleanup);
    if (sub_rc == 0) {
        return; /* worker owns the connection and frees st via cleanup */
    }
    if (sub_rc == 1) {
        /* Async pool unavailable (e.g. unit tests): run synchronously on this
         * thread. The connection is still owned by the handler here. */
        cae_sse_worker(c, st);
    }
    free(st);
    mf_sse_end(c);
    if (sub_rc < 0) {
        respond_error(c, 503, "Event stream is shutting down");
    }
}
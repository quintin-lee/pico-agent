/**
 * @file cloud_automation_events.c
 * @brief Process-local event bus for cloud automation run lifecycle events.
 *
 * The scheduler ticker runs on a background thread with no HTTP context, so
 * run outcomes cannot be pushed through the request-bound mf_sse_* helpers.
 * Instead, subscribers register per-user callbacks here and the publisher
 * (the run executor) fans events out. The SSE endpoint in the controller
 * subscribes for the duration of one request; this keeps the bus free of any
 * csilk server internals and trivially unit-testable.
 *
 * Slots are reference-counted: subscribe/unsubscribe are balanced by the SSE
 * handler, and a publish that races an unsubscribe simply skips freed slots
 * because the lock serialises slot mutation against the publish snapshot.
 */
#include "cloud_automation_events.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define CAE_MAX_SUBSCRIBERS 64

typedef struct {
    _Atomic int64_t          user_id;
    cloud_automation_event_fn fn;
    void*                    udata;
    _Atomic int              refs;
    int                      active;
} cae_subscriber_t;

static cae_subscriber_t g_subs[CAE_MAX_SUBSCRIBERS];
static pthread_mutex_t  g_lock = PTHREAD_MUTEX_INITIALIZER;

cloud_automation_sub_id_t
cloud_automation_events_subscribe(int64_t user_id,
                                  cloud_automation_event_fn fn,
                                  void* udata)
{
    if (!fn || user_id <= 0) {
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    cloud_automation_sub_id_t id = 0;
    for (int i = 0; i < CAE_MAX_SUBSCRIBERS; i++) {
        if (!g_subs[i].active) {
            g_subs[i].active = 1;
            atomic_store_explicit(&g_subs[i].user_id, user_id, memory_order_release);
            g_subs[i].fn = fn;
            g_subs[i].udata = udata;
            atomic_store_explicit(&g_subs[i].refs, 1, memory_order_release);
            id = (cloud_automation_sub_id_t)(i + 1); /* 1-based; 0 = invalid */
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return id;
}

void
cloud_automation_events_unsubscribe(cloud_automation_sub_id_t sub_id)
{
    if (sub_id == 0 || sub_id > CAE_MAX_SUBSCRIBERS) {
        return;
    }
    pthread_mutex_lock(&g_lock);
    cae_subscriber_t* s = &g_subs[sub_id - 1];
    if (s->active) {
        int refs = atomic_fetch_sub_explicit(&s->refs, 1, memory_order_acq_rel) - 1;
        if (refs <= 0) {
            s->active = 0;
            atomic_store_explicit(&s->user_id, 0, memory_order_release);
            s->fn = NULL;
            s->udata = NULL;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

void
cloud_automation_events_publish(int64_t user_id, const char* topic, const char* data_json)
{
    if (!topic || !topic[0] || user_id <= 0) {
        return;
    }
    /* Snapshot matching subscribers under the lock, then invoke outside it so
     * a slow subscriber cannot block publishers or other subscribers. */
    cloud_automation_event_fn fns[CAE_MAX_SUBSCRIBERS];
    void*                    udatas[CAE_MAX_SUBSCRIBERS];
    int                      count = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < CAE_MAX_SUBSCRIBERS && count < CAE_MAX_SUBSCRIBERS; i++) {
        if (g_subs[i].active &&
            atomic_load_explicit(&g_subs[i].user_id, memory_order_acquire) == user_id) {
            fns[count] = g_subs[i].fn;
            udatas[count] = g_subs[i].udata;
            count++;
        }
    }
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < count; i++) {
        fns[i](user_id, topic, data_json, udatas[i]);
    }
}

void
cloud_automation_events_clear(void)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < CAE_MAX_SUBSCRIBERS; i++) {
        g_subs[i].active = 0;
        atomic_store_explicit(&g_subs[i].user_id, 0, memory_order_release);
        g_subs[i].fn = NULL;
        g_subs[i].udata = NULL;
        atomic_store_explicit(&g_subs[i].refs, 0, memory_order_release);
    }
    pthread_mutex_unlock(&g_lock);
}
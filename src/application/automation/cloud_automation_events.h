#pragma once

/**
 * @file cloud_automation_events.h
 * @brief Process-local publish/subscribe bus for cloud automation events.
 *
 * The scheduler ticker and the async run executor live on background threads
 * without an HTTP context, so they cannot use the request-bound mf_sse_*
 * helpers. This bus lets them publish run lifecycle events that the SSE
 * endpoint (/api/ai/automations/events) fans out to subscribed clients.
 *
 * Threading model: a fixed subscriber table guarded by a mutex. Publish
 * snapshots matching subscribers under the lock and invokes callbacks outside
 * it, so a slow subscriber cannot block publishers. Subscribe/unsubscribe are
 * balanced by the SSE handler for the lifetime of one request.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque subscription handle; 0 means invalid. */
typedef uint64_t cloud_automation_sub_id_t;

/**
 * @brief Subscriber callback. Invoked on the publishing thread; must return
 *        quickly (queue the frame for async delivery if blocking).
 * @param user_id  the event's target user
 * @param topic    event topic, e.g. "run/started", "run/finished"
 * @param data_json serialized JSON payload (owned by the bus; do not free)
 * @param udata    caller context passed to subscribe
 */
typedef void (*cloud_automation_event_fn)(int64_t user_id,
                                          const char* topic,
                                          const char* data_json,
                                          void* udata);

/**
 * @brief Register a subscriber for one user's events.
 * @return subscription handle (>0), or 0 on invalid arguments / table full.
 */
cloud_automation_sub_id_t cloud_automation_events_subscribe(int64_t user_id,
                                                            cloud_automation_event_fn fn,
                                                            void* udata);

/** @brief Release a subscription handle (idempotent for 0). */
void cloud_automation_events_unsubscribe(cloud_automation_sub_id_t sub_id);

/**
 * @brief Publish an event to every subscriber of @p user_id.
 * @param topic      non-empty topic string
 * @param data_json  serialized JSON payload (may be NULL for empty)
 */
void cloud_automation_events_publish(int64_t user_id, const char* topic, const char* data_json);

/** @brief Drop all subscriptions (process shutdown / test isolation). */
void cloud_automation_events_clear(void);

#ifdef __cplusplus
}
#endif
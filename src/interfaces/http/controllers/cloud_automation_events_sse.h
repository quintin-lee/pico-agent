#pragma once

#include "csilk/csilk.h"

/**
 * @file cloud_automation_events_sse.h
 * @brief SSE run-event stream handler for cloud automations.
 *
 * Extracted from cloud_automation_controller.c to keep both translation units
 * under the file-size threshold. The handler bridges the process-local
 * automation event bus (cloud_automation_events.h) to an SSE response via the
 * async SSE worker pool.
 */

/**
 * @brief GET /api/ai/automations/events — stream run lifecycle events (SSE).
 *
 * Subscribes the current user to the automation event bus and forwards
 * run/started, run/finished and run/failed events as SSE frames until the
 * client disconnects or the server shuts down.
 */
void api_cloud_automations_events_sse(csilk_ctx_t* c);
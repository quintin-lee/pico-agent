#pragma once

#include "common/pool_fwd.h"
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file cloud_automation_scheduler.h
 * @brief Server-resident scheduler for cloud (serve-side) automations.
 *
 * A lightweight ticker thread wakes every few seconds, atomically claims due
 * definitions from the cloud_automation table, computes the next fire time
 * with the shared schedule_cron module, and executes each run as a persistent
 * async task (dedupe key prevents double-firing across restarts). Runs create
 * a normal chat session and stream through the unified AI runtime, so results
 * land in the same session list every client already syncs.
 *
 * Gated by PICO_AGENT_CLOUD_AUTOMATIONS (default "1"); set to "0" to disable
 * without a rebuild. See docs/design/2026-12-28-cloud-automation-scheduler-rfc.md.
 */

/** Start the scheduler ticker thread. Idempotent; returns 0 on success. */
int cloud_automation_scheduler_start(csilk_db_pool_t* pool);

/** Signal the ticker to stop and join the thread. Safe to call when stopped. */
void cloud_automation_scheduler_stop(void);

/** True when the scheduler is enabled by configuration/env. */
bool cloud_automation_scheduler_enabled(void);

/**
 * @brief Submit an immediate manual run for one definition (used by the API).
 * @return 0 on success, non-zero on validation/submit failure.
 */
int cloud_automation_scheduler_run_now(csilk_db_pool_t* pool, int64_t user_id, const char* id);

#ifdef __cplusplus
}
#endif
#pragma once

/**
 * @file instance_guard.h
 * @brief Backend single-instance lease registry & multi-replica startup/runtime detector.
 *
 * Tracks active backend instances in the shared database (`runtime_instances` table,
 * SQLite and PostgreSQL compatible) so accidental multi-replica deployments emit
 * actionable warnings and expose opaque instance identity on `/healthz`.
 */

#include "common/pool_fwd.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MF_INSTANCE_ID_MAX 64
#define MF_INSTANCE_HOST_MAX 128
#define MF_INSTANCE_DEFAULT_TTL 90
#define MF_INSTANCE_DEFAULT_BEAT 30
#define MF_INSTANCE_MULTI_REPLICA_WARNING                                                          \
    "multiple active backend instances detected; in-memory FX and market index caches are "        \
    "single-instance only"

typedef struct mf_instance_guard_s mf_instance_guard_t;

typedef struct mf_instance_guard_options_s {
    const char* instance_id;
    const char* hostname;
    int64_t     pid;
    int         lease_ttl_sec;
    int         heartbeat_interval_sec;
    bool        start_heartbeat_thread;
} mf_instance_guard_options_t;

typedef struct mf_instance_status_s {
    bool    active;
    char    instance_id[MF_INSTANCE_ID_MAX];
    int64_t started_at;
    int64_t last_heartbeat_at;
    int     active_instances;
    int     peer_count;
    bool    multi_replica_detected;
    bool    probe_degraded;
} mf_instance_status_t;

/**
 * @brief Generate a 24-character lowercase hexadecimal opaque instance identifier.
 * @return 0 on success, -1 if @p out is NULL or @p out_cap < 25.
 */
int mf_instance_guard_generate_id(char* out, size_t out_cap);

/**
 * @brief Register this backend instance, perform an immediate multi-replica probe,
 *        and optionally launch a periodic heartbeat renewal thread.
 *
 * A failed database probe degrades gracefully (`probe_degraded = true`) rather
 * than aborting startup, so callers can inspect status via
 * mf_instance_guard_get_status().
 *
 * @return 0 on success, -1 on invalid arguments or allocation failure.
 */
int mf_instance_guard_start(csilk_db_pool_t*                   pool,
                            const mf_instance_guard_options_t* opts,
                            mf_instance_guard_t**              out_guard);

/**
 * @brief Renew this instance's lease and re-probe active peers.
 * @param now_ts Unix epoch seconds; values <= 0 use time(NULL).
 * @return 0 on success, -1 on invalid guard or degraded database probe.
 */
int mf_instance_guard_heartbeat(mf_instance_guard_t* guard, int64_t now_ts);

/**
 * @brief Copy a thread-safe snapshot of @p guard's current status.
 */
void mf_instance_guard_get_status(const mf_instance_guard_t* guard,
                                  mf_instance_status_t*      out_status);

/**
 * @brief Publish @p guard as the process-wide active guard read by `/healthz`.
 */
void mf_instance_guard_set_active(mf_instance_guard_t* guard);

/**
 * @brief Clear the process-wide active guard if it matches @p guard.
 */
void mf_instance_guard_clear_active(const mf_instance_guard_t* guard);

/**
 * @brief Copy a lock-safe in-memory snapshot of the active guard status (zero DB I/O).
 */
void mf_instance_guard_get_active_status(mf_instance_status_t* out_status);

/**
 * @brief Stop the heartbeat thread, clear active status, delete this instance's
 *        lease row (best-effort), and free @p guard.
 */
void mf_instance_guard_stop(mf_instance_guard_t* guard);

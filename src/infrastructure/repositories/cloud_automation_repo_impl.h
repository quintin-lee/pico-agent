#pragma once

#include "csilk/csilk.h"
#include "common/db.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Cloud automation repository (table `cloud_automation`, V002).
 *
 * All functions are user-scoped where the schema carries user_id; the
 * scheduler tick path queries across users by due time.
 */

typedef struct {
    const char* id;
    int64_t     user_id;
    const char* name;
    const char* prompt;
    const char* schedule_kind; /* interval | cron */
    const char* schedule_expr;
    const char* tz;            /* IANA timezone; NULL/"system" = server-local */
    const char* model;         /* nullable */
    const char* provider;      /* nullable */
    bool        enabled;
} cloud_automation_def_t;

/** Sentinel next_run_at stamped on a claimed row until the caller computes
 *  the real fire time (year 9999 in epoch ms). */
#define CLOUD_AUTOMATION_CLAIMED_SENTINEL_MS ((int64_t)253402300799000LL)

/**
 * @brief Insert or replace a cloud automation definition.
 * @param next_run_at precomputed next fire time (epoch ms) by the caller.
 * @return 0 on success, -1 on error.
 */
int cloud_automation_repo_upsert(csilk_db_pool_t* pool,
                                 const cloud_automation_def_t* def,
                                 int64_t next_run_at,
                                 int64_t now_ms);

/** @brief Delete a definition scoped to user_id. Returns 1 if a row was removed. */
int cloud_automation_repo_delete(csilk_db_pool_t* pool, int64_t user_id, const char* id);

/** @brief Toggle enabled flag scoped to user_id. Returns 1 on success, 0 if missing. */
int cloud_automation_repo_set_enabled(csilk_db_pool_t* pool,
                                      int64_t user_id,
                                      const char* id,
                                      bool enabled);

/**
 * @brief Fetch one definition as JSON (id/user_id/name/prompt/schedule_kind/
 *        schedule_expr/model/provider/enabled/last_run_at/next_run_at).
 *        Caller frees. Returns NULL when not found or on error.
 */
csilk_json_t* cloud_automation_repo_get(csilk_db_pool_t* pool, int64_t user_id, const char* id);

/** @brief List definitions for a user, newest first. Caller frees; NULL on error. */
csilk_json_t* cloud_automation_repo_list(csilk_db_pool_t* pool, int64_t user_id);

/**
 * @brief Atomically claim one due definition: conditional UPDATE stamps
 *        last_run_at and pushes next_run_at to the far future (sentinel),
 *        so concurrent workers cannot both win the same row. The caller then
 *        computes the real next fire time and calls
 *        cloud_automation_repo_set_next_run. Returns the claimed row as JSON
 *        (caller frees) or NULL when nothing was claimed / on error.
 */
csilk_json_t* cloud_automation_repo_claim_one(csilk_db_pool_t* pool, int64_t now_ms);

/** @brief Set the real next_run_at after a successful claim. */
int cloud_automation_repo_set_next_run(csilk_db_pool_t* pool, const char* id, int64_t next_run_at);

/** @brief Record a finished run. Returns run id (>0) or -1 on error. */
int64_t cloud_automation_run_repo_insert(csilk_db_pool_t* pool,
                                         const char* automation_id,
                                         int64_t user_id,
                                         int64_t session_id, /* <=0 for NULL */
                                         const char* status,
                                         const char* error,
                                         int64_t started_ms,
                                         int64_t finished_ms);

/** @brief Mark stale pending/running runs as failed after a restart. */
int cloud_automation_run_repo_fail_stale(csilk_db_pool_t* pool);

/** @brief Paged run history for one automation (user-scoped). Caller frees. */
csilk_json_t* cloud_automation_run_repo_list(csilk_db_pool_t* pool,
                                             int64_t user_id,
                                             const char* automation_id,
                                             int limit);

#ifdef __cplusplus
}
#endif
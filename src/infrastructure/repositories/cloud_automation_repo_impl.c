/**
 * @file cloud_automation_repo_impl.c
 * @brief SQLite implementation of the cloud automation repository (V002).
 */
#include "cloud_automation_repo_impl.h"

#include <stdio.h>
#include <string.h>

int
cloud_automation_repo_upsert(csilk_db_pool_t* pool,
                             const cloud_automation_def_t* def,
                             int64_t next_run_at,
                             int64_t now_ms)
{
    if (!pool || !def || !def->id || !def->id[0] || def->user_id <= 0 ||
        !def->name || !def->name[0] || !def->prompt || !def->prompt[0] ||
        !def->schedule_kind || !def->schedule_expr) {
        return -1;
    }
    const csilk_db_param_t params[] = {
        db_param_text(def->id),
        db_param_i64(def->user_id),
        db_param_text(def->name),
        db_param_text(def->prompt),
        db_param_text(def->schedule_kind),
        db_param_text(def->schedule_expr),
        db_param_nullable_text(def->tz),
        def->model ? db_param_text(def->model) : db_param_null(),
        def->provider ? db_param_text(def->provider) : db_param_null(),
        db_param_i64(def->enabled ? 1 : 0),
        db_param_i64(next_run_at),
        db_param_i64(now_ms),
        db_param_i64(now_ms),
        csilk_db_params_end()};
    int rc = csilk_db_exec_param_typed(
        pool,
        "INSERT INTO cloud_automation (id, user_id, name, prompt, schedule_kind, "
        "schedule_expr, tz, model, provider, enabled, last_run_at, next_run_at, "
        "created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET name=excluded.name, prompt=excluded.prompt, "
        "schedule_kind=excluded.schedule_kind, schedule_expr=excluded.schedule_expr, "
        "tz=excluded.tz, model=excluded.model, provider=excluded.provider, "
        "enabled=excluded.enabled, next_run_at=excluded.next_run_at, "
        "updated_at=excluded.updated_at",
        params);
    return rc == 0 ? 0 : -1;
}

int
cloud_automation_repo_delete(csilk_db_pool_t* pool, int64_t user_id, const char* id)
{
    if (!pool || user_id <= 0 || !id || !id[0]) {
        return -1;
    }
    const csilk_db_param_t params[] = {db_param_i64(user_id), db_param_text(id),
                                       csilk_db_params_end()};
    int rc = csilk_db_exec_param_typed(
        pool, "DELETE FROM cloud_automation WHERE user_id=? AND id=?", params);
    if (rc != 0) {
        return -1;
    }
    return 1;
}

int
cloud_automation_repo_set_enabled(csilk_db_pool_t* pool,
                                  int64_t user_id,
                                  const char* id,
                                  bool enabled)
{
    if (!pool || user_id <= 0 || !id || !id[0]) {
        return -1;
    }
    const csilk_db_param_t params[] = {db_param_i64(enabled ? 1 : 0),
                                       db_param_i64(user_id),
                                       db_param_text(id),
                                       csilk_db_params_end()};
    int rc = csilk_db_exec_param_typed(
        pool,
        "UPDATE cloud_automation SET enabled=?, updated_at=strftime('%s','now')*1000 "
        "WHERE user_id=? AND id=?",
        params);
    return rc == 0 ? 1 : -1;
}

static const char* k_def_select_cols =
    "id, user_id, name, prompt, schedule_kind, schedule_expr, tz, model, provider, "
    "enabled, last_run_at, next_run_at, created_at, updated_at";

csilk_json_t*
cloud_automation_repo_get(csilk_db_pool_t* pool, int64_t user_id, const char* id)
{
    if (!pool || user_id <= 0 || !id || !id[0]) {
        return NULL;
    }
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT %s FROM cloud_automation WHERE user_id=? AND id=?", k_def_select_cols);
    const csilk_db_param_t params[] = {db_param_i64(user_id), db_param_text(id),
                                       csilk_db_params_end()};
    csilk_json_t* rows = csilk_db_query_param_json_typed(pool, sql, params);
    if (!rows) {
        return NULL;
    }
    csilk_json_t* out = NULL;
    if (csilk_json_array_size(rows) > 0) {
        /* Rebuild a standalone object: array_get returns a borrowed pointer. */
        const csilk_json_t* src = csilk_json_array_get(rows, 0);
        static const char* k_keys[] = {"id", "user_id", "name", "prompt", "schedule_kind",
                                       "schedule_expr", "tz", "model", "provider", "enabled",
                                       "last_run_at", "next_run_at", "created_at", "updated_at"};
        out = csilk_json_object();
        for (size_t k = 0; k < sizeof(k_keys) / sizeof(k_keys[0]); k++) {
            const csilk_json_t* v = csilk_json_get(src, k_keys[k]);
            if (!v) {
                csilk_json_add_null(out, k_keys[k]);
            } else if (csilk_json_is_string(v)) {
                csilk_json_add_string(out, k_keys[k], csilk_json_get_string(src, k_keys[k]));
            } else if (csilk_json_is_number(v)) {
                csilk_json_add_number(out, k_keys[k], csilk_json_get_number(src, k_keys[k]));
            } else if (csilk_json_is_bool(v)) {
                csilk_json_add_bool(out, k_keys[k], csilk_json_as_bool(v, false));
            }
        }
    }
    csilk_json_free(rows);
    return out;
}

csilk_json_t*
cloud_automation_repo_list(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return NULL;
    }
    char sql[640];
    snprintf(sql, sizeof(sql),
             "SELECT %s FROM cloud_automation WHERE user_id=? ORDER BY created_at DESC",
             k_def_select_cols);
    const csilk_db_param_t params[] = {db_param_i64(user_id), csilk_db_params_end()};
    return csilk_db_query_param_json_typed(pool, sql, params);
}

csilk_json_t*
cloud_automation_repo_claim_one(csilk_db_pool_t* pool, int64_t now_ms)
{
    if (!pool) {
        return NULL;
    }
    /* Pick the earliest due row, then claim it with a conditional UPDATE so
     * concurrent workers cannot both win. The sentinel next_run_at keeps the
     * row out of the due set until the caller sets the real value. */
    char select_sql[640];
    snprintf(select_sql, sizeof(select_sql),
             "SELECT %s FROM cloud_automation WHERE enabled=1 AND next_run_at>0 "
             "AND next_run_at<=? ORDER BY next_run_at ASC LIMIT 1",
             k_def_select_cols);
    const csilk_db_param_t select_params[] = {db_param_i64(now_ms), csilk_db_params_end()};
    csilk_json_t* rows = csilk_db_query_param_json_typed(pool, select_sql, select_params);
    if (!rows || csilk_json_array_size(rows) == 0) {
        if (rows) {
            csilk_json_free(rows);
        }
        return NULL;
    }
    const csilk_json_t* row = csilk_json_array_get(rows, 0);
    const char* id = row ? csilk_json_get_string(row, "id") : NULL;
    if (!id) {
        csilk_json_free(rows);
        return NULL;
    }
    /* The slot being claimed (the due next_run_at) doubles as the dedupe
     * key seed, so a retry of the same fire collapses while the next slot
     * still runs. Capture it before the claim overwrites next_run_at. */
    int64_t fired_slot = row ? db_get_int(row, "next_run_at") : 0;
    if (fired_slot <= 0) {
        fired_slot = now_ms;
    }
    /* Five placeholders, five bindings: last_run_at, next_run_at (sentinel),
     * updated_at, then the WHERE clause id + due-guard. A missing binding here
     * silently misaligns every subsequent parameter. */
    const csilk_db_param_t claim_params[] = {
        db_param_i64(now_ms),                          /* last_run_at */
        db_param_i64(CLOUD_AUTOMATION_CLAIMED_SENTINEL_MS), /* next_run_at */
        db_param_i64(now_ms),                          /* updated_at */
        db_param_text(id),                             /* WHERE id=? */
        db_param_i64(now_ms),                          /* AND next_run_at<=? */
        csilk_db_params_end()};
    int rc = csilk_db_exec_param_typed(
        pool,
        "UPDATE cloud_automation SET last_run_at=?, next_run_at=?, updated_at=? "
        "WHERE id=? AND next_run_at<=?",
        claim_params);
    csilk_json_t* out = NULL;
    if (rc == 0) {
        out = csilk_json_object();
        static const struct {
            const char* key;
            int kind;
        } k_row_map[] = {
            {"id", 0},          {"user_id", 1},   {"name", 0},
            {"prompt", 0},      {"schedule_kind", 0}, {"schedule_expr", 0},
            {"tz", 0},          {"model", 0},       {"provider", 0},  {"enabled", 2},
            {"last_run_at", 1}, {"next_run_at", 1},
        };
        for (size_t k = 0; k < sizeof(k_row_map) / sizeof(k_row_map[0]); k++) {
            const csilk_json_t* v = csilk_json_get(row, k_row_map[k].key);
            if (!v) {
                continue;
            }
            if (k_row_map[k].kind == 0 && csilk_json_is_string(v)) {
                csilk_json_add_string(out, k_row_map[k].key, csilk_json_get_string(row, k_row_map[k].key));
            } else if (k_row_map[k].kind == 1 && csilk_json_is_number(v)) {
                csilk_json_add_number(out, k_row_map[k].key, csilk_json_get_number(row, k_row_map[k].key));
            } else if (k_row_map[k].kind == 2) {
                csilk_json_add_bool(out, k_row_map[k].key, csilk_json_as_bool(v, false));
            }
        }
        /* Expose the claimed slot so the scheduler can dedupe on it. */
        csilk_json_add_number(out, "fired_slot", (double)fired_slot);
    }
    csilk_json_free(rows);
    return out;
}

int
cloud_automation_repo_set_next_run(csilk_db_pool_t* pool, const char* id, int64_t next_run_at)
{
    if (!pool || !id || !id[0]) {
        return -1;
    }
    const csilk_db_param_t params[] = {db_param_i64(next_run_at), db_param_text(id),
                                       csilk_db_params_end()};
    int rc = csilk_db_exec_param_typed(
        pool, "UPDATE cloud_automation SET next_run_at=? WHERE id=?", params);
    return rc == 0 ? 0 : -1;
}

int64_t
cloud_automation_run_repo_insert(csilk_db_pool_t* pool,
                                 const char* automation_id,
                                 int64_t user_id,
                                 int64_t session_id,
                                 const char* status,
                                 const char* error,
                                 int64_t started_ms,
                                 int64_t finished_ms)
{
    if (!pool || !automation_id || !automation_id[0] || user_id <= 0 || !status) {
        return -1;
    }
    const csilk_db_param_t params[] = {
        db_param_text(automation_id),
        db_param_i64(user_id),
        session_id > 0 ? db_param_i64(session_id) : db_param_null(),
        db_param_text(status),
        error && error[0] ? db_param_text(error) : db_param_null(),
        db_param_i64(started_ms),
        finished_ms > 0 ? db_param_i64(finished_ms) : db_param_null(),
        csilk_db_params_end()};
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "INSERT INTO cloud_automation_run (automation_id, user_id, session_id, status, "
        "error, started_at, finished_at) VALUES (?, ?, ?, ?, ?, ?, ?) RETURNING id",
        params);
    if (!res || csilk_json_array_size(res) == 0) {
        if (res) {
            csilk_json_free(res);
        }
        return -1;
    }
    int64_t id = db_get_int(csilk_json_array_get(res, 0), "id");
    csilk_json_free(res);
    return id > 0 ? id : -1;
}

int
cloud_automation_run_repo_fail_stale(csilk_db_pool_t* pool)
{
    if (!pool) {
        return -1;
    }
    int rc = csilk_db_exec(
        pool,
        "UPDATE cloud_automation_run SET status='failed', "
        "error='server restart interrupted the run', finished_at=strftime('%s','now')*1000 "
        "WHERE status IN ('pending', 'running')");
    return rc == 0 ? 0 : -1;
}

csilk_json_t*
cloud_automation_run_repo_list(csilk_db_pool_t* pool,
                               int64_t user_id,
                               const char* automation_id,
                               int limit)
{
    if (!pool || user_id <= 0 || limit <= 0) {
        return NULL;
    }
    if (limit > 200) {
        limit = 200;
    }
    if (automation_id && automation_id[0]) {
        const csilk_db_param_t params[] = {db_param_i64(user_id),
                                           db_param_text(automation_id),
                                           db_param_i64(limit),
                                           csilk_db_params_end()};
        return csilk_db_query_param_json_typed(
            pool,
            "SELECT id, automation_id, session_id, status, error, started_at, finished_at "
            "FROM cloud_automation_run WHERE user_id=? AND automation_id=? "
            "ORDER BY started_at DESC LIMIT ?",
            params);
    }
    const csilk_db_param_t params[] = {db_param_i64(user_id), db_param_i64(limit),
                                       csilk_db_params_end()};
    return csilk_db_query_param_json_typed(
        pool,
        "SELECT id, automation_id, session_id, status, error, started_at, finished_at "
        "FROM cloud_automation_run WHERE user_id=? ORDER BY started_at DESC LIMIT ?",
        params);
}
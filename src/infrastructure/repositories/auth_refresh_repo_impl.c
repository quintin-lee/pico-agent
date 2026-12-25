#include "infrastructure/repositories/auth_repo_impl.h"
#include "common/db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
populate_refresh_token_from_row(const csilk_json_t* row, mf_refresh_token_t* out_record)
{
    if (!row || !out_record) {
        return;
    }
    memset(out_record, 0, sizeof(*out_record));
    out_record->id = (int64_t)db_get_int(row, "id");
    out_record->user_id = (int64_t)db_get_int(row, "user_id");
    const char* s = csilk_json_get_string(row, "device_id");
    if (s) {
        snprintf(out_record->device_id, sizeof(out_record->device_id), "%s", s);
    }
    s = csilk_json_get_string(row, "device_name");
    if (s) {
        snprintf(out_record->device_name, sizeof(out_record->device_name), "%s", s);
    }
    s = csilk_json_get_string(row, "token_hash");
    if (s) {
        snprintf(out_record->token_hash, sizeof(out_record->token_hash), "%s", s);
    }
    out_record->token_version = (int64_t)db_get_int(row, "token_version");
    out_record->expires_at = (int64_t)db_get_int(row, "expires_at");
    out_record->last_used_at = (int64_t)db_get_int(row, "last_used_at");
    out_record->revoked_at = (int64_t)db_get_int(row, "revoked_at");
    out_record->created_at = (int64_t)db_get_int(row, "created_at");
}

int
mf_auth_repo_create_refresh_token(csilk_db_pool_t* pool,
                                  int64_t          user_id,
                                  const char*      device_id,
                                  const char*      device_name,
                                  const char*      token_hash,
                                  int64_t          token_version,
                                  int64_t          expires_at,
                                  int64_t          now_ts)
{
    if (!pool || user_id <= 0 || !device_id || !device_id[0] || !token_hash || !token_hash[0]) {
        return -1;
    }

    const char* safe_name = (device_name && device_name[0]) ? device_name : "";

    /* When the same user re-registers a fingerprint on the same device, first revoke that device's historical unrevoked Refresh Tokens */
    csilk_json_t* rev_res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE user_refresh_tokens SET revoked_at = ? "
        "WHERE user_id = ? AND device_id = ? AND revoked_at IS NULL",
        (const csilk_db_param_t[]){db_param_i64(now_ts),
                                   db_param_i64(user_id),
                                   db_param_text(device_id),
                                   csilk_db_params_end()});
    if (rev_res) {
        csilk_json_free(rev_res);
    }

    csilk_json_t* ins_res = csilk_db_query_param_json_typed(
        pool,
        "INSERT INTO user_refresh_tokens "
        "(user_id, device_id, device_name, token_hash, token_version, expires_at, last_used_at, "
        "created_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?) RETURNING id",
        (const csilk_db_param_t[]){db_param_i64(user_id),
                                   db_param_text(device_id),
                                   db_param_text(safe_name),
                                   db_param_text(token_hash),
                                   db_param_i64(token_version),
                                   db_param_i64(expires_at),
                                   db_param_i64(now_ts),
                                   db_param_i64(now_ts),
                                   csilk_db_params_end()});
    if (!ins_res) {
        return -1;
    }
    int ok = (csilk_json_array_size(ins_res) > 0) ? 0 : -1;
    csilk_json_free(ins_res);
    return ok;
}

int
mf_auth_repo_find_refresh_token_by_hash(csilk_db_pool_t*    pool,
                                        const char*         token_hash,
                                        mf_refresh_token_t* out_record)
{
    if (!pool || !token_hash || !token_hash[0] || !out_record) {
        return -1;
    }
    memset(out_record, 0, sizeof(*out_record));

    csilk_json_t* res = csilk_db_query_param_json(
        pool,
        "SELECT id, user_id, device_id, device_name, token_hash, token_version, "
        "expires_at, last_used_at, revoked_at, created_at "
        "FROM user_refresh_tokens "
        "WHERE token_hash = ? AND revoked_at IS NULL",
        (const char*[]){token_hash, NULL});
    if (!res) {
        return -1;
    }
    if (csilk_json_array_size(res) == 0) {
        csilk_json_free(res);
        return -1;
    }
    const csilk_json_t* row = csilk_json_array_get(res, 0);
    populate_refresh_token_from_row(row, out_record);
    csilk_json_free(res);
    return (out_record->id > 0) ? 0 : -1;
}

int
mf_auth_repo_rotate_refresh_token(csilk_db_pool_t* pool,
                                  int64_t          record_id,
                                  const char*      old_token_hash,
                                  const char*      new_token_hash,
                                  int64_t          new_expires_at,
                                  int64_t          now_ts)
{
    if (!pool || record_id <= 0 || !old_token_hash || !old_token_hash[0] || !new_token_hash ||
        !new_token_hash[0]) {
        return -1;
    }

    csilk_json_t* res =
        csilk_db_query_param_json_typed(pool,
                                        "UPDATE user_refresh_tokens "
                                        "SET token_hash = ?, expires_at = ?, last_used_at = ? "
                                        "WHERE id = ? AND token_hash = ? AND revoked_at IS NULL "
                                        "RETURNING id",
                                        (const csilk_db_param_t[]){db_param_text(new_token_hash),
                                                                   db_param_i64(new_expires_at),
                                                                   db_param_i64(now_ts),
                                                                   db_param_i64(record_id),
                                                                   db_param_text(old_token_hash),
                                                                   csilk_db_params_end()});
    if (!res) {
        return -1;
    }
    int rc = (csilk_json_array_size(res) > 0) ? 0 : -2;
    csilk_json_free(res);
    return rc;
}

int
mf_auth_repo_revoke_refresh_token_by_device(csilk_db_pool_t* pool,
                                            int64_t          user_id,
                                            const char*      device_id,
                                            int64_t          now_ts)
{
    if (!pool || user_id <= 0 || !device_id || !device_id[0]) {
        return -1;
    }

    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE user_refresh_tokens SET revoked_at = ? "
        "WHERE user_id = ? AND device_id = ? AND revoked_at IS NULL",
        (const csilk_db_param_t[]){db_param_i64(now_ts),
                                   db_param_i64(user_id),
                                   db_param_text(device_id),
                                   csilk_db_params_end()});
    if (!res) {
        return -1;
    }
    csilk_json_free(res);
    return 0;
}

int
mf_auth_repo_revoke_all_refresh_tokens(csilk_db_pool_t* pool, int64_t user_id, int64_t now_ts)
{
    if (!pool || user_id <= 0) {
        return -1;
    }

    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE user_refresh_tokens SET revoked_at = ? "
        "WHERE user_id = ? AND revoked_at IS NULL",
        (const csilk_db_param_t[]){
            db_param_i64(now_ts), db_param_i64(user_id), csilk_db_params_end()});
    if (!res) {
        return -1;
    }
    csilk_json_free(res);
    return 0;
}

/* ── Cross-device login tickets and device sessions (auth_device_tickets) ─── */

int
mf_auth_repo_create_device_ticket(csilk_db_pool_t* pool,
                                  int64_t          user_id,
                                  const char*      token_hash,
                                  int64_t          token_version,
                                  int64_t          expires_at,
                                  int64_t          now_ts)
{
    if (!pool || user_id <= 0 || !token_hash || !token_hash[0]) {
        return -1;
    }
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "INSERT INTO auth_device_tickets "
        "(user_id, token_hash, token_version, expires_at, created_at) "
        "VALUES (?, ?, ?, ?, ?) RETURNING id",
        (const csilk_db_param_t[]){db_param_i64(user_id),
                                   db_param_text(token_hash),
                                   db_param_i64(token_version),
                                   db_param_i64(expires_at),
                                   db_param_i64(now_ts),
                                   csilk_db_params_end()});
    if (!res) {
        return -1;
    }
    int ok = (csilk_json_array_size(res) > 0) ? 0 : -1;
    csilk_json_free(res);
    return ok;
}

int
mf_auth_repo_consume_device_ticket(csilk_db_pool_t* pool,
                                   const char*      token_hash,
                                   int64_t          now_ts,
                                   int64_t*         out_user_id,
                                   int64_t*         out_token_version)
{
    if (!pool || !token_hash || !token_hash[0] || !out_user_id || !out_token_version) {
        return -1;
    }
    *out_user_id = 0;
    *out_token_version = -1;

    /* Single statement: only an unused, unexpired ticket can be consumed;
       writing used_at makes replay impossible even under concurrency. */
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE auth_device_tickets SET used_at = ? "
        "WHERE token_hash = ? AND used_at IS NULL AND expires_at > ? "
        "RETURNING user_id, token_version",
        (const csilk_db_param_t[]){db_param_i64(now_ts),
                                   db_param_text(token_hash),
                                   db_param_i64(now_ts),
                                   csilk_db_params_end()});
    if (!res || csilk_json_array_size(res) == 0) {
        if (res) {
            csilk_json_free(res);
        }
        return -1;
    }
    const csilk_json_t* row = csilk_json_array_get(res, 0);
    *out_user_id = (int64_t)db_get_int(row, "user_id");
    *out_token_version = (int64_t)db_get_int(row, "token_version");
    csilk_json_free(res);
    return (*out_user_id > 0) ? 0 : -1;
}

int
mf_auth_repo_list_device_sessions(csilk_db_pool_t*     pool,
                                  int64_t              user_id,
                                  int64_t              now_ts,
                                  mf_device_session_t* out_items,
                                  size_t               cap,
                                  size_t*              out_count)
{
    if (!pool || user_id <= 0 || !out_items || cap == 0 || !out_count) {
        return -1;
    }
    *out_count = 0;

    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "SELECT t.id, t.device_id, t.device_name, t.last_used_at, t.created_at "
        "FROM user_refresh_tokens t "
        "JOIN users u ON u.id = t.user_id "
        "WHERE t.user_id = ? AND t.revoked_at IS NULL AND t.expires_at > ? "
        "AND t.token_version = COALESCE(u.token_version, 0) "
        "ORDER BY t.created_at DESC LIMIT ?",
        (const csilk_db_param_t[]){db_param_i64(user_id),
                                   db_param_i64(now_ts),
                                   db_param_i64((int64_t)cap),
                                   csilk_db_params_end()});
    if (!res) {
        return -1;
    }
    size_t n = csilk_json_array_size(res);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* row = csilk_json_array_get(res, i);
        mf_device_session_t* item = &out_items[i];
        memset(item, 0, sizeof(*item));
        item->id = (int64_t)db_get_int(row, "id");
        const char* s = csilk_json_get_string(row, "device_id");
        if (s) {
            snprintf(item->device_id, sizeof(item->device_id), "%s", s);
        }
        s = csilk_json_get_string(row, "device_name");
        if (s) {
            snprintf(item->device_name, sizeof(item->device_name), "%s", s);
        }
        item->last_used_at = (int64_t)db_get_int(row, "last_used_at");
        item->created_at = (int64_t)db_get_int(row, "created_at");
    }
    *out_count = n;
    csilk_json_free(res);
    return 0;
}

int
mf_auth_repo_revoke_refresh_token_by_id(csilk_db_pool_t* pool,
                                        int64_t          user_id,
                                        int64_t          record_id,
                                        int64_t          now_ts)
{
    if (!pool || user_id <= 0 || record_id <= 0) {
        return -1;
    }
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE user_refresh_tokens SET revoked_at = ? "
        "WHERE id = ? AND user_id = ? AND revoked_at IS NULL RETURNING id",
        (const csilk_db_param_t[]){db_param_i64(now_ts),
                                   db_param_i64(record_id),
                                   db_param_i64(user_id),
                                   csilk_db_params_end()});
    if (!res) {
        return -1;
    }
    int rc = (csilk_json_array_size(res) > 0) ? 0 : -2;
    csilk_json_free(res);
    return rc;
}

#include "infrastructure/repositories/auth_repo_impl_priv.h"
#include "infrastructure/config/secret.h"
#include "common/db.h"
#include <stdio.h>
#include <string.h>

/* --- SQL statements inlined from repositories/auth_repo.c --- */

void
auth_repo_impl_priv_populate_user_from_row(const csilk_json_t* row, mf_user_t* out_user)
{
    if (!row || !out_user) {
        return;
    }
    out_user->id = (int64_t)db_get_int(row, "id");
    const char* s = csilk_json_get_string(row, "username");
    if (s) {
        snprintf(out_user->username, sizeof(out_user->username), "%s", s);
    }
    s = csilk_json_get_string(row, "password");
    if (!s) {
        s = csilk_json_get_string(row, "password_hash");
    }
    if (s) {
        snprintf(out_user->password_hash, sizeof(out_user->password_hash), "%s", s);
    }
    out_user->token_version = (int64_t)db_get_int(row, "token_version");
    out_user->totp_enabled = (db_get_bool(row, "totp_enabled") != 0);
    s = csilk_json_get_string(row, "totp_secret");
    if (s) {
        snprintf(out_user->totp_secret, sizeof(out_user->totp_secret), "%s", s);
    }
    s = csilk_json_get_string(row, "totp_backup_codes");
    if (s) {
        snprintf(out_user->totp_backup_codes, sizeof(out_user->totp_backup_codes), "%s", s);
    }
    s = csilk_json_get_string(row, "oauth_provider");
    if (s) {
        snprintf(out_user->oauth_provider, sizeof(out_user->oauth_provider), "%s", s);
    }
    s = csilk_json_get_string(row, "role");
    snprintf(out_user->role, sizeof(out_user->role), "%s", (s && s[0]) ? s : "user");
    out_user->disabled = (db_get_bool(row, "disabled") != 0);
    s = csilk_json_get_string(row, "created_at");
    if (s) {
        snprintf(out_user->created_at, sizeof(out_user->created_at), "%s", s);
    }
}

int
mf_auth_repo_find_by_username(csilk_db_pool_t* pool, const char* username, mf_user_t* out_user)
{
    if (!pool || !username || !username[0] || !out_user) {
        return -1;
    }
    memset(out_user, 0, sizeof(*out_user));
    csilk_json_t* res = csilk_db_query_param_json(
        pool,
        "SELECT id, username, password, token_version, totp_secret, totp_enabled, "
        "totp_backup_codes, COALESCE(oauth_provider, '') AS oauth_provider, "
        "COALESCE(role, 'user') AS role, COALESCE(disabled, 0) AS disabled, "
        "COALESCE(CAST(created_at AS TEXT), '') AS created_at "
        "FROM users WHERE username = ?",
        (const char*[]){username, NULL});
    if (!res || csilk_json_array_size(res) == 0) {
        if (res) {
            csilk_json_free(res);
        }
        return 1;
    }
    auth_repo_impl_priv_populate_user_from_row(csilk_json_array_get(res, 0), out_user);
    csilk_json_free(res);
    return 0;
}

int
mf_auth_repo_get_by_id(csilk_db_pool_t* pool, int64_t user_id, mf_user_t* out_user)
{
    if (!pool || user_id <= 0 || !out_user) {
        return -1;
    }
    memset(out_user, 0, sizeof(*out_user));
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "SELECT id, username, password, token_version, totp_secret, totp_enabled, "
        "totp_backup_codes, COALESCE(oauth_provider, '') AS oauth_provider, "
        "COALESCE(role, 'user') AS role, COALESCE(disabled, 0) AS disabled, "
        "COALESCE(CAST(created_at AS TEXT), '') AS created_at "
        "FROM users WHERE id = ?",
        (const csilk_db_param_t[]){db_param_i64(user_id), csilk_db_params_end()});
    if (!res || csilk_json_array_size(res) == 0) {
        if (res) {
            csilk_json_free(res);
        }
        return 1;
    }
    auth_repo_impl_priv_populate_user_from_row(csilk_json_array_get(res, 0), out_user);
    csilk_json_free(res);
    return 0;
}

int
mf_auth_repo_create_with_role(csilk_db_pool_t* pool,
                              const char*      username,
                              const char*      password_hash,
                              const char*      role,
                              int64_t*         out_id)
{
    if (!pool || !username || !password_hash) {
        return -1;
    }
    const char*   safe_role = (role && strcmp(role, "admin") == 0) ? "admin" : "user";
    csilk_json_t* res = csilk_db_query_param_json(
        pool,
        "INSERT INTO users (username, password, role) VALUES (?, ?, ?) RETURNING id",
        (const char*[]){username, password_hash, safe_role, NULL});
    int64_t id = 0;
    if (res && csilk_json_array_size(res) > 0) {
        id = db_get_int(csilk_json_array_get(res, 0), "id");
    }
    if (res) {
        csilk_json_free(res);
    }
    if (id <= 0) {
        return -1;
    }
    if (out_id) {
        *out_id = id;
    }
    return 0;
}

int
mf_auth_repo_create(csilk_db_pool_t* pool,
                    const char*      username,
                    const char*      password_hash,
                    int64_t*         out_id)
{
    return mf_auth_repo_create_with_role(pool, username, password_hash, "user", out_id);
}

int
mf_auth_repo_update_password(csilk_db_pool_t* pool, int64_t user_id, const char* password_hash)
{
    if (!pool || user_id <= 0 || !password_hash) {
        return -1;
    }
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE users SET password = ? WHERE id = ? RETURNING id",
        (const csilk_db_param_t[]){
            db_param_text(password_hash), db_param_i64(user_id), csilk_db_params_end()});
    int rc = (res && csilk_json_array_size(res) > 0) ? 0 : -1;
    if (res) {
        csilk_json_free(res);
    }
    return rc;
}

int
mf_auth_repo_update_token_version(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return -1;
    }
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE users SET token_version = token_version + 1 WHERE id = ? RETURNING id",
        (const csilk_db_param_t[]){db_param_i64(user_id), csilk_db_params_end()});
    int rc = (res && csilk_json_array_size(res) > 0) ? 0 : -1;
    if (res) {
        csilk_json_free(res);
    }
    return rc;
}

int
mf_auth_repo_set_totp_secret(csilk_db_pool_t* pool, int64_t user_id, const char* secret)
{
    if (!pool || user_id <= 0) {
        return -1;
    }
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE users SET totp_secret = ? WHERE id = ? RETURNING id",
        (const csilk_db_param_t[]){
            db_param_text(secret), db_param_i64(user_id), csilk_db_params_end()});
    int rc = (res && csilk_json_array_size(res) > 0) ? 0 : -1;
    if (res) {
        csilk_json_free(res);
    }
    return rc;
}

int
mf_auth_repo_enable_totp(csilk_db_pool_t* pool, int64_t user_id, const char* backup_codes_json)
{
    if (!pool || user_id <= 0) {
        return -1;
    }
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE users SET totp_enabled = TRUE, totp_backup_codes = ? WHERE id = ? RETURNING id",
        (const csilk_db_param_t[]){
            db_param_text(backup_codes_json), db_param_i64(user_id), csilk_db_params_end()});
    int rc = (res && csilk_json_array_size(res) > 0) ? 0 : -1;
    if (res) {
        csilk_json_free(res);
    }
    return rc;
}

int
mf_auth_repo_disable_totp(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return -1;
    }
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE users SET totp_secret = '', totp_enabled = FALSE, totp_backup_codes = '' "
        "WHERE id = ? RETURNING id",
        (const csilk_db_param_t[]){db_param_i64(user_id), csilk_db_params_end()});
    int rc = (res && csilk_json_array_size(res) > 0) ? 0 : -1;
    if (res) {
        csilk_json_free(res);
    }
    return rc;
}

int
mf_auth_repo_update_backup_codes(csilk_db_pool_t* pool,
                                 int64_t          user_id,
                                 const char*      backup_codes_json)
{
    if (!pool || user_id <= 0 || !backup_codes_json) {
        return -1;
    }
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE users SET totp_backup_codes = ? WHERE id = ? RETURNING id",
        (const csilk_db_param_t[]){
            db_param_text(backup_codes_json), db_param_i64(user_id), csilk_db_params_end()});
    int rc = (res && csilk_json_array_size(res) > 0) ? 0 : -1;
    if (res) {
        csilk_json_free(res);
    }
    return rc;
}

int
mf_auth_repo_cas_backup_codes(csilk_db_pool_t* pool,
                              int64_t          user_id,
                              const char*      expected_backup_codes_json,
                              const char*      next_backup_codes_json)
{
    if (!pool || user_id <= 0 || !expected_backup_codes_json || !next_backup_codes_json) {
        return -1;
    }
    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "UPDATE users SET totp_backup_codes = ? WHERE id = ? AND totp_backup_codes = ? "
        "RETURNING id",
        (const csilk_db_param_t[]){db_param_text(next_backup_codes_json),
                                   db_param_i64(user_id),
                                   db_param_text(expected_backup_codes_json),
                                   csilk_db_params_end()});
    if (!res) {
        return -1;
    }
    int rc = (csilk_json_array_size(res) > 0) ? 0 : 1;
    csilk_json_free(res);
    return rc;
}

int
mf_auth_repo_count(csilk_db_pool_t* pool)
{
    if (!pool) {
        return 0;
    }
    csilk_json_t* res = csilk_db_query_param_json(
        pool, "SELECT COUNT(*) as count FROM users", (const char*[]){NULL});
    int count = 0;
    if (res && csilk_json_array_size(res) > 0) {
        count = (int)db_get_int(csilk_json_array_get(res, 0), "count");
    }
    if (res) {
        csilk_json_free(res);
    }
    return count;
}

int
mf_auth_repo_is_initialized(csilk_db_pool_t* pool)
{
    if (!pool) {
        return 0;
    }
    return mf_auth_repo_count(pool) > 0;
}

int64_t
mf_auth_repo_get_instance_admin_id(csilk_db_pool_t* pool)
{
    if (!pool) {
        return 0;
    }
    csilk_db_pool_t* db_pool = pool;
    csilk_json_t*    res = csilk_db_query_param_json(
        db_pool,
        "SELECT id as admin_id FROM users WHERE COALESCE(role, 'user') = 'admin' "
           "AND COALESCE(disabled, 0) = 0 ORDER BY id ASC LIMIT 1",
        (const char*[]){NULL});
    if (!res) {
        return 0;
    }
    int64_t admin_id = 0;
    if (csilk_json_array_size(res) > 0) {
        admin_id = db_get_int(csilk_json_array_get(res, 0), "admin_id");
    }
    csilk_json_free(res);
    if (admin_id > 0 || !config_secret_is_test_mode()) {
        return admin_id;
    }

    /* Test-only fallback for pure SQL fixtures without an explicit role='admin' row. */
    csilk_json_t* has_explicit = csilk_db_query_param_json(
        db_pool,
        "SELECT COUNT(*) as cnt FROM users WHERE COALESCE(role, 'user') = 'admin'",
        (const char*[]){NULL});
    if (!has_explicit) {
        return 0;
    }
    int64_t explicit_cnt = 0;
    if (csilk_json_array_size(has_explicit) > 0) {
        explicit_cnt = db_get_int(csilk_json_array_get(has_explicit, 0), "cnt");
    }
    csilk_json_free(has_explicit);
    if (explicit_cnt > 0) {
        return 0;
    }

    csilk_json_t* fallback = csilk_db_query_param_json(
        db_pool,
        "SELECT MIN(id) as admin_id FROM users WHERE COALESCE(disabled, 0) = 0",
        (const char*[]){NULL});
    if (fallback && csilk_json_array_size(fallback) > 0) {
        admin_id = db_get_int(csilk_json_array_get(fallback, 0), "admin_id");
    }
    if (fallback) {
        csilk_json_free(fallback);
    }
    return admin_id;
}

int
mf_auth_repo_is_instance_admin(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return 0;
    }
    csilk_db_pool_t* db_pool = pool;
    csilk_json_t*    res = csilk_db_query_param_json_typed(
        db_pool,
        "SELECT COALESCE(role, 'user') AS role, COALESCE(disabled, 0) AS disabled "
           "FROM users WHERE id = ?",
        (const csilk_db_param_t[]){db_param_i64(user_id), csilk_db_params_end()});
    if (!res) {
        return 0;
    }
    int  is_admin = 0;
    bool found_active = false;
    if (csilk_json_array_size(res) > 0) {
        const csilk_json_t* row = csilk_json_array_get(res, 0);
        const char*         role = csilk_json_get_string(row, "role");
        int                 disabled = db_get_bool(row, "disabled");
        if (disabled == 0) {
            found_active = true;
            if (role && strcmp(role, "admin") == 0) {
                is_admin = 1;
            }
        }
    }
    csilk_json_free(res);
    if (is_admin) {
        return 1;
    }
    if (!found_active || !config_secret_is_test_mode()) {
        return 0;
    }

    /* Test-only fallback for pure SQL fixtures without an explicit role='admin' row. */
    csilk_json_t* has_explicit = csilk_db_query_param_json(
        db_pool,
        "SELECT COUNT(*) as cnt FROM users WHERE COALESCE(role, 'user') = 'admin'",
        (const char*[]){NULL});
    if (!has_explicit) {
        return 0;
    }
    int64_t explicit_cnt = 0;
    if (csilk_json_array_size(has_explicit) > 0) {
        explicit_cnt = db_get_int(csilk_json_array_get(has_explicit, 0), "cnt");
    }
    csilk_json_free(has_explicit);
    if (explicit_cnt > 0) {
        return 0;
    }
    int64_t fallback_id = mf_auth_repo_get_instance_admin_id(db_pool);
    return (fallback_id > 0 && user_id == fallback_id) ? 1 : 0;
}

int
mf_auth_repo_delete_user_cascade_ex(csilk_db_pool_t* pool,
                                    int64_t          user_id,
                                    char*            out_err,
                                    size_t           out_err_sz)
{
    if (!pool || user_id <= 0) {
        if (out_err && out_err_sz > 0) snprintf(out_err, out_err_sz, "Invalid user id");
        return -1;
    }
    const csilk_db_param_t uid_params[] = {db_param_i64(user_id), csilk_db_params_end()};
    static const char* const k_cleanup_sqls[] = {
        "DELETE FROM ai_traces WHERE user_id = ? OR session_id IN (SELECT id FROM ai_sessions WHERE user_id = ?)",
        "DELETE FROM ai_session_summaries WHERE user_id = ? OR session_id IN (SELECT id FROM ai_sessions WHERE user_id = ?)",
        "DELETE FROM ai_messages WHERE session_id IN (SELECT id FROM ai_sessions WHERE user_id = ?)",
        "DELETE FROM ai_sessions WHERE user_id = ?",
        "DELETE FROM ai_user_memories WHERE user_id = ?",
        "DELETE FROM ai_memory_sync_outbox WHERE user_id = ?",
        "DELETE FROM mcp_server_tool WHERE user_id = ?",
        "DELETE FROM mcp_server WHERE user_id = ?",
        "DELETE FROM ai_skills WHERE user_id = ?",
        "DELETE FROM async_tasks WHERE user_id = ?",
        "DELETE FROM ai_consumed_nonces WHERE user_id = ?",
        "DELETE FROM user_refresh_tokens WHERE user_id = ?",
        "DELETE FROM totp_used_steps WHERE user_id = ?",
        "DELETE FROM auth_device_tickets WHERE user_id = ?",
    };
    for (size_t i = 0; i < sizeof(k_cleanup_sqls) / sizeof(k_cleanup_sqls[0]); i++) {
        const csilk_db_param_t* p =
            (i < 2) ? (const csilk_db_param_t[]){db_param_i64(user_id),
                                                 db_param_i64(user_id),
                                                 csilk_db_params_end()}
                    : uid_params;
        if (csilk_db_exec_param_typed(pool, k_cleanup_sqls[i], p) != 0) {
            if (out_err && out_err_sz > 0) {
                snprintf(out_err, out_err_sz, "Failed to delete user dependent records");
            }
            return -1;
        }
    }
    csilk_json_t* del = csilk_db_query_param_json_typed(
        pool, "DELETE FROM users WHERE id = ? RETURNING id", uid_params);
    if (!del) {
        if (out_err && out_err_sz > 0) snprintf(out_err, out_err_sz, "Failed to delete user");
        return -1;
    }
    size_t deleted = csilk_json_array_size(del);
    csilk_json_free(del);
    if (deleted == 0) {
        if (out_err && out_err_sz > 0) snprintf(out_err, out_err_sz, "User not found");
        return -3;
    }
    return 0;
}

#include "application/auth/auth_internal.h"
#include "services/ai/memory/memory_sync.h"

int
auth_usecase_is_instance_admin(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return 0;
    }
    return mf_auth_repo_is_instance_admin(pool, user_id);
}

int64_t
auth_usecase_get_instance_admin_id(csilk_db_pool_t* pool)
{
    if (!pool) {
        return -1;
    }
    return mf_auth_repo_get_instance_admin_id(pool);
}

int
auth_usecase_user_count(csilk_db_pool_t* pool)
{
    if (!pool) {
        return 0;
    }
    return mf_auth_repo_count(pool);
}

int
auth_usecase_setup_first_admin(csilk_db_pool_t*                  pool,
                               csilk_ctx_t*           c,
                               const char*            username,
                               const char*            password_enc,
                               csilk_json_t**         out_data,
                               auth_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !out_data) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Internal server error");
        return -1;
    }

    csilk_db_pool_t* db_pool = pool;
    if (mf_auth_repo_count(db_pool) > 0) {
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "System initialization is complete; repeated setup is forbidden");
        return -1;
    }

    if (!username || !password_enc || strlen(username) < 2) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Username must be at least 2 characters");
        return -1;
    }

    uint8_t pt_buf[512];
    size_t  pt_len = sizeof(pt_buf);
    uint8_t ct_buf[CSILK_RSA_KEY_SIZE];
    if (csilk_base64url_decode(password_enc, ct_buf, sizeof(ct_buf)) < 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid password format");
        return -1;
    }
    if (csilk_rsa_decrypt(auth_key_get_private_pem(),
                          strlen(auth_key_get_private_pem()),
                          ct_buf,
                          CSILK_RSA_KEY_SIZE,
                          pt_buf,
                          &pt_len) != 0 ||
        pt_len == 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to decrypt password");
        return -1;
    }
    if (pt_len < 6) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Password must be at least 6 characters");
        return -1;
    }
    pt_buf[pt_len] = '\0';
    const char* password = (const char*)pt_buf;

    char hashed[MF_BCRYPT_HASH_LEN];
    mf_bcrypt_hash(password, strlen(password), MF_BCRYPT_DEFAULT_COST, hashed);
    OPENSSL_cleanse(pt_buf, sizeof(pt_buf));

    db_tx_scope_t scope;
    if (db_tx_scope_begin(db_pool, "mf_setup_scope", &scope) != 0) {
        OPENSSL_cleanse(hashed, sizeof(hashed));
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Database error");
        return -1;
    }

    if (mf_auth_repo_count(db_pool) > 0) {
        OPENSSL_cleanse(hashed, sizeof(hashed));
        db_tx_scope_rollback(db_pool, &scope);
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "System initialization is complete; repeated setup is forbidden");
        return -1;
    }

    int64_t user_id = 0;
    if (mf_auth_repo_create_with_role(db_pool, username, hashed, "admin", &user_id) != 0 ||
        user_id <= 0) {
        OPENSSL_cleanse(hashed, sizeof(hashed));
        db_tx_scope_rollback(db_pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Initialization failed");
        return -1;
    }
    OPENSSL_cleanse(hashed, sizeof(hashed));

    mf_auth_seed_new_user_defaults(db_pool, user_id);

    if (db_tx_scope_commit(db_pool, &scope) != 0) {
        db_tx_scope_rollback(db_pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to commit transaction");
        return -1;
    }

    char*         token = jwt_generate_token(c, user_id, 0);
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "token", token ? token : "");
    csilk_json_add_number(resp, "expires_in", 86400);
    free(token);

    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

static csilk_json_t*
user_to_summary_json(const mf_user_t* u)
{
    const char*   role = (u->role[0]) ? u->role : "user";
    csilk_json_t* obj = csilk_json_object();
    csilk_json_add_number(obj, "id", (double)u->id);
    csilk_json_add_string(obj, "username", u->username);
    csilk_json_add_string(obj, "role", role);
    csilk_json_add_bool(obj, "is_admin", strcmp(role, "admin") == 0);
    csilk_json_add_bool(obj, "disabled", u->disabled);
    csilk_json_add_bool(obj, "totp_enabled", u->totp_enabled);
    csilk_json_add_string(obj, "oauth_provider", u->oauth_provider);
    csilk_json_add_string(obj, "created_at", u->created_at);
    return obj;
}

static csilk_json_t*
user_summary_to_json(const mf_user_summary_t* u)
{
    const char*   role = (u->role[0]) ? u->role : "user";
    csilk_json_t* obj = csilk_json_object();
    csilk_json_add_number(obj, "id", (double)u->id);
    csilk_json_add_string(obj, "username", u->username);
    csilk_json_add_string(obj, "role", role);
    csilk_json_add_bool(obj, "is_admin", strcmp(role, "admin") == 0);
    csilk_json_add_bool(obj, "disabled", u->disabled);
    csilk_json_add_bool(obj, "totp_enabled", u->totp_enabled);
    csilk_json_add_string(obj, "oauth_provider", u->oauth_provider);
    csilk_json_add_string(obj, "created_at", u->created_at);
    return obj;
}

int
auth_usecase_admin_list_users(csilk_db_pool_t*                         pool,
                              const admin_list_users_cmd_t* cmd,
                              csilk_json_t**                out_data,
                              auth_usecase_result_t*        out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !out_data) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Internal server error");
        return -1;
    }

    int64_t     page = (cmd && cmd->page > 0) ? cmd->page : 1;
    int64_t     page_size = (cmd && cmd->page_size > 0) ? cmd->page_size : 20;
    const char* keyword = cmd ? cmd->keyword : NULL;
    const char* role = cmd ? cmd->role : NULL;
    int         disabled_filter = -1;
    if (cmd && cmd->status) {
        if (strcmp(cmd->status, "active") == 0) {
            disabled_filter = 0;
        } else if (strcmp(cmd->status, "disabled") == 0) {
            disabled_filter = 1;
        }
    }

    mf_user_summary_t* items = NULL;
    int                count = 0;
    int64_t            total = 0;
    if (mf_auth_repo_list_users(
            pool, page, page_size, keyword, role, disabled_filter, &items, &count, &total) != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to query user list");
        return -1;
    }

    mf_user_stats_t stats = {0};
    mf_auth_repo_get_user_stats(pool, &stats);

    csilk_json_t* list = csilk_json_array();
    for (int i = 0; i < count; i++) {
        csilk_json_array_append(list, user_summary_to_json(&items[i]));
    }
    free(items);

    csilk_json_t* stats_obj = csilk_json_object();
    csilk_json_add_number(stats_obj, "total_users", (double)stats.total_users);
    csilk_json_add_number(stats_obj, "active_users", (double)stats.active_users);
    csilk_json_add_number(stats_obj, "admin_users", (double)stats.admin_users);
    csilk_json_add_number(stats_obj, "active_admin_users", (double)stats.active_admin_users);
    csilk_json_add_number(stats_obj, "disabled_users", (double)stats.disabled_users);

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_array(resp, "list", list);
    csilk_json_add_number(resp, "total", (double)total);
    csilk_json_add_number(resp, "page", (double)page);
    csilk_json_add_number(resp, "page_size", (double)page_size);
    csilk_json_add_object(resp, "stats", stats_obj);

    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_admin_create_user(csilk_db_pool_t*                          pool,
                               const admin_create_user_cmd_t* cmd,
                               csilk_ctx_t*                   c,
                               csilk_json_t**                 out_data,
                               auth_usecase_result_t*         out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !cmd || !cmd->username || !out_data) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Missing username or password");
        return -1;
    }

    char        password_buf[512] = {0};
    const char* password = NULL;
    size_t      password_len = 0;
    if (mf_auth_decrypt_password_if_needed(c,
                                           cmd->password_enc,
                                           cmd->plain_password,
                                           password_buf,
                                           sizeof(password_buf),
                                           &password,
                                           &password_len) != 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to decrypt password");
        return -1;
    }

    char err[256];
    if (mf_auth_rule_validate_username(cmd->username, err, sizeof(err)) != 0 ||
        mf_auth_rule_validate_password(password, err, sizeof(err)) != 0) {
        OPENSSL_cleanse(password_buf, sizeof(password_buf));
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "%s", err);
        return -1;
    }

    const char* role = (cmd->role && cmd->role[0]) ? cmd->role : "user";
    if (mf_auth_rule_validate_role(role, err, sizeof(err)) != 0) {
        OPENSSL_cleanse(password_buf, sizeof(password_buf));
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "%s", err);
        return -1;
    }

    mf_user_t existing = {0};
    if (mf_auth_repo_find_by_username(pool, cmd->username, &existing) == 0) {
        OPENSSL_cleanse(password_buf, sizeof(password_buf));
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "Username already exists");
        return -1;
    }

    char hashed[MF_BCRYPT_HASH_LEN];
    mf_auth_store_bcrypt_hash(password, hashed);
    OPENSSL_cleanse(password_buf, sizeof(password_buf));

    csilk_db_pool_t* db_pool = pool;
    db_tx_scope_t    scope;
    if (db_tx_scope_begin(db_pool, "mf_admin_create_user", &scope) != 0) {
        OPENSSL_cleanse(hashed, sizeof(hashed));
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Database error");
        return -1;
    }

    int64_t user_id = 0;
    if (mf_auth_repo_create_with_role(db_pool, cmd->username, hashed, role, &user_id) != 0 ||
        user_id <= 0) {
        OPENSSL_cleanse(hashed, sizeof(hashed));
        db_tx_scope_rollback(db_pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to create user");
        return -1;
    }
    OPENSSL_cleanse(hashed, sizeof(hashed));

    mf_auth_seed_new_user_defaults(db_pool, user_id);

    if (db_tx_scope_commit(db_pool, &scope) != 0) {
        db_tx_scope_rollback(db_pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to commit transaction");
        return -1;
    }

    mf_user_t created = {0};
    if (mf_auth_repo_get_by_id(db_pool, user_id, &created) != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to read newly created user");
        return -1;
    }

    *out_data = user_to_summary_json(&created);
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_admin_update_user(csilk_db_pool_t*                          pool,
                               const admin_update_user_cmd_t* cmd,
                               csilk_json_t**                 out_data,
                               auth_usecase_result_t*         out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !cmd || cmd->target_user_id <= 0 || cmd->actor_user_id <= 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid parameter");
        return -1;
    }

    db_tx_scope_t scope;
    if (db_tx_scope_begin(pool, "mf_admin_upd_user", &scope) != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to start database transaction");
        return -1;
    }

    mf_user_t target = {0};
    if (mf_auth_repo_get_by_id(pool, cmd->target_user_id, &target) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "User not found");
        return -1;
    }

    const char* current_role = target.role[0] ? target.role : "user";
    const char* next_role = (cmd->role && cmd->role[0]) ? cmd->role : current_role;
    bool        next_disabled = cmd->has_disabled ? cmd->disabled : target.disabled;
    bool        target_is_active_admin = (strcmp(current_role, "admin") == 0 && !target.disabled);
    int         active_admin_count = mf_auth_repo_count_active_admins(pool);
    if (active_admin_count < 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to query administrator count");
        return -1;
    }

    char err[256];
    if (mf_auth_rule_can_update_user(cmd->actor_user_id,
                                     cmd->target_user_id,
                                     target_is_active_admin,
                                     next_role,
                                     next_disabled,
                                     active_admin_count,
                                     err,
                                     sizeof(err)) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "%s", err);
        return -1;
    }

    bool changed_role = (cmd->role && cmd->role[0] && strcmp(cmd->role, current_role) != 0);
    bool changed_disabled = (cmd->has_disabled && cmd->disabled != target.disabled);

    if (changed_role && mf_auth_repo_update_role(pool, cmd->target_user_id, next_role) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to update user role");
        return -1;
    }
    if (changed_disabled &&
        mf_auth_repo_set_disabled(pool, cmd->target_user_id, next_disabled) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to update user status");
        return -1;
    }

    if ((changed_disabled && next_disabled) || changed_role) {
        if (mf_auth_repo_update_token_version(pool, cmd->target_user_id) != 0) {
            db_tx_scope_rollback(pool, &scope);
            out_res->code = 500;
            snprintf(out_res->message, sizeof(out_res->message), "Failed to revoke user sessions");
            return -1;
        }
    }

    if (db_tx_scope_commit(pool, &scope) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to commit user update transaction");
        return -1;
    }

    if ((changed_disabled && next_disabled) || changed_role) {
        mf_auth_invalidate_user_jwt(cmd->target_user_id);
    }

    if (out_data) {
        mf_user_t updated = {0};
        if (mf_auth_repo_get_by_id(pool, cmd->target_user_id, &updated) == 0) {
            *out_data = user_to_summary_json(&updated);
        }
    }

    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_admin_reset_password(csilk_db_pool_t*                             pool,
                                  const admin_reset_password_cmd_t* cmd,
                                  csilk_ctx_t*                      c,
                                  auth_usecase_result_t*            out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !cmd || cmd->target_user_id <= 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid parameter");
        return -1;
    }

    mf_user_t target = {0};
    if (mf_auth_repo_get_by_id(pool, cmd->target_user_id, &target) != 0) {
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "User not found");
        return -1;
    }

    int         rc = -1;
    char        password_buf[512] = {0};
    char        new_hashed[MF_BCRYPT_HASH_LEN] = {0};
    const char* password = NULL;
    size_t      password_len = 0;
    if (mf_auth_decrypt_password_if_needed(c,
                                           cmd->new_password_enc,
                                           cmd->plain_password,
                                           password_buf,
                                           sizeof(password_buf),
                                           &password,
                                           &password_len) != 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to decrypt password");
        goto cleanup;
    }

    char err[256];
    if (mf_auth_rule_validate_password(password, err, sizeof(err)) != 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "%s", err);
        goto cleanup;
    }

    mf_auth_store_bcrypt_hash(password, new_hashed);

    db_tx_scope_t scope;
    if (db_tx_scope_begin(pool, "mf_admin_reset_pw", &scope) != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to start database transaction");
        goto cleanup;
    }
    if (mf_auth_repo_update_password(pool, cmd->target_user_id, new_hashed) != 0 ||
        mf_auth_repo_update_token_version(pool, cmd->target_user_id) != 0 ||
        db_tx_scope_commit(pool, &scope) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to reset user password");
        goto cleanup;
    }

    mf_auth_invalidate_user_jwt(cmd->target_user_id);
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "Password reset successfully");
    rc = 0;

cleanup:
    OPENSSL_cleanse(password_buf, sizeof(password_buf));
    OPENSSL_cleanse(new_hashed, sizeof(new_hashed));
    return rc;
}

int
auth_usecase_admin_disable_2fa(csilk_db_pool_t* pool, int64_t target_user_id, auth_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || target_user_id <= 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid parameter");
        return -1;
    }

    mf_user_t target = {0};
    if (mf_auth_repo_get_by_id(pool, target_user_id, &target) != 0) {
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "User not found");
        return -1;
    }

    db_tx_scope_t scope;
    if (db_tx_scope_begin(pool, "mf_admin_dis_2fa", &scope) != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to start database transaction");
        return -1;
    }
    if (mf_auth_repo_disable_totp(pool, target_user_id) != 0 ||
        mf_auth_repo_update_token_version(pool, target_user_id) != 0 ||
        db_tx_scope_commit(pool, &scope) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to disable user's two-factor authentication");
        return -1;
    }

    mf_auth_invalidate_user_jwt(target_user_id);
    mf_auth_totp_replay_clear_user(pool, target_user_id);
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "Two-factor authentication disabled for this user");
    return 0;
}

int
auth_usecase_admin_delete_user(csilk_db_pool_t*                  pool,
                               int64_t                actor_user_id,
                               int64_t                target_user_id,
                               auth_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || actor_user_id <= 0 || target_user_id <= 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid parameter");
        return -1;
    }

    db_tx_scope_t scope;
    if (db_tx_scope_begin(pool, "mf_admin_del_user", &scope) != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to start database transaction");
        return -1;
    }

    mf_user_t target = {0};
    if (mf_auth_repo_get_by_id(pool, target_user_id, &target) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "User not found");
        return -1;
    }

    const char* current_role = target.role[0] ? target.role : "user";
    bool        target_is_active_admin = (strcmp(current_role, "admin") == 0 && !target.disabled);
    int         active_admin_count = mf_auth_repo_count_active_admins(pool);
    if (active_admin_count < 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to query administrator count");
        return -1;
    }

    char err[256];
    if (mf_auth_rule_can_delete_user(actor_user_id,
                                     target_user_id,
                                     target_is_active_admin,
                                     active_admin_count,
                                     err,
                                     sizeof(err)) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "%s", err);
        return -1;
    }

    char del_err[256] = {0};
    int  del_rc =
        mf_auth_repo_delete_user_cascade_ex(pool, target_user_id, del_err, sizeof(del_err));
    if (del_rc != 0 || db_tx_scope_commit(pool, &scope) != 0) {
        db_tx_scope_rollback(pool, &scope);
        if (del_rc == -2) {
            out_res->code = 1004;
            snprintf(out_res->message,
                     sizeof(out_res->message),
                     "%s",
                     del_err[0] ? del_err : "Cross-user reference conflict; cannot delete");
        } else if (del_rc == -3) {
            out_res->code = 1003;
            snprintf(out_res->message, sizeof(out_res->message), "User not found");
        } else {
            out_res->code = 500;
            snprintf(out_res->message,
                     sizeof(out_res->message),
                     "%s",
                     del_err[0] ? del_err : "Failed to delete user");
        }
        return -1;
    }

    mf_auth_invalidate_user_jwt(target_user_id);
    mf_auth_totp_replay_clear_user(pool, target_user_id);
    ai_memory_sync_on_user_purged(target_user_id);
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "User deleted");
    return 0;
}

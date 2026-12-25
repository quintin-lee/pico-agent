#include "application/auth/auth_internal.h"
#include "application/auth/usecases_admin_priv.h"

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
auth_usecase_setup_first_admin(csilk_db_pool_t*       pool,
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
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "System initialization is complete; repeated setup is forbidden");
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
    char priv_pem[4096] = {0};
    if (auth_key_copy_private_pem(priv_pem, sizeof(priv_pem)) != 0) {
        OPENSSL_cleanse(priv_pem, sizeof(priv_pem));
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Server key unavailable");
        return -1;
    }
    int dec_rc = csilk_rsa_decrypt(priv_pem,
                                   strlen(priv_pem),
                                   ct_buf,
                                   CSILK_RSA_KEY_SIZE,
                                   pt_buf,
                                   &pt_len);
    OPENSSL_cleanse(priv_pem, sizeof(priv_pem));
    if (dec_rc != 0 || pt_len == 0) {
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
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "System initialization is complete; repeated setup is forbidden");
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
auth_usecase_admin_list_users(csilk_db_pool_t*              pool,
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
auth_usecase_admin_create_user(csilk_db_pool_t*               pool,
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

    *out_data = usecases_admin_priv_user_to_summary_json(&created);
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

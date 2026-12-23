#include "application/auth/auth_internal.h"
#include <stdatomic.h>

static _Atomic(mf_auth_jwt_invalidator_fn) g_jwt_invalidator = NULL;
static _Atomic uint64_t                    g_dummy_bcrypt_count = 0;
static const char k_dummy_bcrypt_hash[] =
    "$2a$12$abcdefghijklmnopqrstuuABCDEFGHIJKLMNOPQRSTUVWXYZ01234";

uint64_t
auth_usecase_dummy_bcrypt_count(void)
{
    return atomic_load_explicit(&g_dummy_bcrypt_count, memory_order_relaxed);
}

void
auth_usecase_set_jwt_invalidator(mf_auth_jwt_invalidator_fn fn)
{
    atomic_store_explicit(&g_jwt_invalidator, fn, memory_order_release);
}

void
mf_auth_invalidate_user_jwt(int64_t user_id)
{
    mf_auth_jwt_invalidator_fn fn = atomic_load_explicit(&g_jwt_invalidator, memory_order_acquire);
    if (fn) {
        fn(user_id);
    }
}

void
mf_auth_store_bcrypt_hash(const char* password, char* out)
{
    mf_bcrypt_hash(password, strlen(password), PICO_AGENT_BCRYPT_COST, out);
}

int
auth_usecase_verify_and_upgrade_password(
    csilk_db_pool_t* pool, int64_t user_id, const char* password, size_t password_len, const char* stored_hash)
{
    if (!password || !stored_hash || stored_hash[0] == '\0') {
        return -1;
    }

    if (mf_bcrypt_verify(password, password_len, stored_hash) == 0) {
        return 0;
    }

    if (strlen(stored_hash) == 61 &&
        mf_legacy_bcrypt_v090_verify(password, password_len, stored_hash) == 0) {
        /* Compatibility upgrade: transparently upgrade legacy csilk < v1.2.0 algorithm hashes to current OpenBSD bcrypt hashes */
        if (pool && user_id > 0) {
            char upgraded[MF_BCRYPT_HASH_LEN];
            mf_bcrypt_hash(password, password_len, PICO_AGENT_BCRYPT_COST, upgraded);
            mf_auth_repo_update_password(pool, user_id, upgraded);
            OPENSSL_cleanse(upgraded, sizeof(upgraded));
        }
        return 0;
    }

    return -1;
}

int
mf_auth_decrypt_password_if_needed(csilk_ctx_t* c,
                                   const char*  enc,
                                   const char*  plain,
                                   char*        out_buf,
                                   size_t       out_cap,
                                   const char** out_pwd,
                                   size_t*      out_len)
{
    (void)c;
    *out_pwd = NULL;
    *out_len = 0;

    const char* enc_to_try = enc;
    if (!enc_to_try && plain && strlen(plain) > 100) {
        enc_to_try = plain;
    }

    if (enc_to_try && enc_to_try[0]) {
        size_t cap = out_cap;
        if (auth_key_decrypt(enc_to_try, out_buf, &cap) == 0 && cap > 0) {
            *out_pwd = out_buf;
            *out_len = cap;
            return 0;
        }
        return -1;
    }

    if (plain && plain[0]) {
        *out_pwd = plain;
        *out_len = strlen(plain);
        return 0;
    }

    return 0;
}

bool
mf_auth_is_registration_allowed(void)
{
    char        reg_cfg[32] = {0};
    const char* v = config_env_get("ENABLE_REGISTRATION", reg_cfg, sizeof(reg_cfg), "1");
    return !v || v[0] == '1' || strcasecmp(v, "true") == 0;
}

void
mf_auth_seed_new_user_defaults(csilk_db_pool_t* db_pool, int64_t user_id)
{
    /* pico-agent: does not preseed domain default data; only retains the default skill seed entry */
    skill_usecase_seed_defaults(db_pool, user_id);
    (void)db_pool;
    (void)user_id;
}

int
auth_usecase_register(csilk_db_pool_t*                      pool,
                      const register_user_cmd_t* cmd,
                      csilk_ctx_t*               c,
                      csilk_json_t**             out_data,
                      auth_usecase_result_t*     out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !cmd || !cmd->username) {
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
        snprintf(out_res->message, sizeof(out_res->message), "Username must be at least 2 characters and password at least 6 characters");
        return -1;
    }

    /* Fast pre-check (avoids wasting bcrypt computation on obvious conflicts or closed registration); authoritative check is re-run inside the transaction */
    mf_user_t check_user = {0};
    if (mf_auth_repo_find_by_username(pool, cmd->username, &check_user) == 0) {
        OPENSSL_cleanse(password_buf, sizeof(password_buf));
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "Username already exists");
        return -1;
    }

    bool allow_registration = mf_auth_is_registration_allowed();
    int  pre_count = mf_auth_repo_count(pool);
    if (!mf_auth_rule_can_register(pre_count, allow_registration)) {
        OPENSSL_cleanse(password_buf, sizeof(password_buf));
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "User registration is currently disabled");
        return -1;
    }

    char hashed[MF_BCRYPT_HASH_LEN];
    mf_auth_store_bcrypt_hash(password, hashed);
    OPENSSL_cleanse(password_buf, sizeof(password_buf));

    csilk_db_pool_t* db_pool = pool;
    db_tx_scope_t    scope;
    if (db_tx_scope_begin(db_pool, "mf_register_scope", &scope) != 0) {
        OPENSSL_cleanse(hashed, sizeof(hashed));
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Database error");
        return -1;
    }

    memset(&check_user, 0, sizeof(check_user));
    if (mf_auth_repo_find_by_username(db_pool, cmd->username, &check_user) == 0) {
        OPENSSL_cleanse(hashed, sizeof(hashed));
        db_tx_scope_rollback(db_pool, &scope);
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "Username already exists");
        return -1;
    }

    /* Registration gate: the first user (system bootstrap) must always be allowed; subsequent users are controlled by ENABLE_REGISTRATION */
    int user_count = mf_auth_repo_count(db_pool);
    if (!mf_auth_rule_can_register(user_count, allow_registration)) {
        OPENSSL_cleanse(hashed, sizeof(hashed));
        db_tx_scope_rollback(db_pool, &scope);
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "User registration is currently disabled");
        return -1;
    }

    const char* initial_role = (user_count == 0) ? "admin" : "user";
    int64_t     user_id = 0;
    if (mf_auth_repo_create_with_role(db_pool, cmd->username, hashed, initial_role, &user_id) !=
            0 ||
        user_id <= 0) {
        OPENSSL_cleanse(hashed, sizeof(hashed));
        db_tx_scope_rollback(db_pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Registration failed");
        return -1;
    }
    OPENSSL_cleanse(hashed, sizeof(hashed));

    /* Seed default data for the new user */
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
    if (token) {
        free(token);
    }

    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_login(csilk_db_pool_t*                   pool,
                   const login_user_cmd_t* cmd,
                   csilk_ctx_t*            c,
                   csilk_json_t**          out_data,
                   auth_usecase_result_t*  out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !cmd || !cmd->username) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Missing username or password");
        return -1;
    }

    int         rc = -1;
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
        goto cleanup;
    }

    if (!password) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Missing username or password");
        goto cleanup;
    }

    mf_user_t user = {0};
    if (mf_auth_repo_find_by_username(pool, cmd->username, &user) != 0 ||
        user.password_hash[0] == '\0') {
        (void)mf_bcrypt_verify(password, password_len, k_dummy_bcrypt_hash);
        atomic_fetch_add_explicit(&g_dummy_bcrypt_count, 1, memory_order_relaxed);
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid username or password");
        goto cleanup;
    }

    if (auth_usecase_verify_and_upgrade_password(
            pool, user.id, password, password_len, user.password_hash) != 0) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid username or password");
        goto cleanup;
    }

    if (user.disabled) {
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "Account is disabled; please contact the administrator");
        goto cleanup;
    }

    /* Lazy seed: idempotently backfill default tags for existing users on their next login (covers both 2FA and non-2FA paths) */
    skill_usecase_seed_defaults(pool, user.id);

    int is_2fa_active = (user.totp_secret[0] != '\0') &&
                        (user.totp_enabled || (user.totp_backup_codes[0] != '\0' &&
                                               strcmp(user.totp_backup_codes, "[]") != 0));

    if (is_2fa_active) {
        char*         temp_token = jwt_generate_temp_token(c, user.id, user.token_version, 300);
        csilk_json_t* resp = csilk_json_object();
        csilk_json_add_bool(resp, "require_2fa", true);
        csilk_json_add_string(resp, "temp_token", temp_token ? temp_token : "");
        if (temp_token) {
            free(temp_token);
        }

        *out_data = resp;
        out_res->code = 0;
        snprintf(out_res->message, sizeof(out_res->message), "ok");
        rc = 0;
        goto cleanup;
    }

    char*         token = jwt_generate_token(c, user.id, user.token_version);
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "token", token ? token : "");
    csilk_json_add_number(resp, "expires_in", 86400);
    if (token) {
        free(token);
    }

    /* Cross-device long-lived session: when the frontend passes device_id, also issue a device-bound refresh token.
       When absent, retain legacy behavior (24h JWT only) for compatibility with existing callers. */
    if (cmd->device_id && cmd->device_id[0]) {
        (void)auth_usecase_issue_refresh_token(
            pool, user.id, cmd->device_id, cmd->device_name, user.token_version, resp);
    }

    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    rc = 0;

cleanup:
    OPENSSL_cleanse(password_buf, sizeof(password_buf));
    return rc;
}

int
auth_usecase_me(csilk_db_pool_t*                  pool,
                int64_t                user_id,
                csilk_json_t**         out_data,
                auth_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || user_id <= 0 || !out_data) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Unauthorized");
        return -1;
    }

    mf_user_t user = {0};
    if (mf_auth_repo_get_by_id(pool, user_id, &user) != 0) {
        out_res->code = 1003;
        snprintf(out_res->message, sizeof(out_res->message), "User not found");
        return -1;
    }
    if (user.disabled) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Unauthorized");
        return -1;
    }

    const char*   role = user.role[0] ? user.role : "user";
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_number(resp, "id", (double)user.id);
    csilk_json_add_string(resp, "username", user.username);
    csilk_json_add_string(resp, "role", role);
    csilk_json_add_bool(resp, "is_admin", strcmp(role, "admin") == 0);
    csilk_json_add_bool(resp, "totp_enabled", user.totp_enabled);
    csilk_json_add_string(resp, "oauth_provider", user.oauth_provider);
    csilk_json_add_string(resp, "created_at", user.created_at);

    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_change_password(csilk_db_pool_t*                        pool,
                             const change_password_cmd_t* cmd,
                             csilk_ctx_t*                 c,
                             auth_usecase_result_t*       out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !cmd || cmd->user_id <= 0 || !cmd->old_password_enc || !cmd->new_password_enc) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Old and new passwords must not be empty");
        return -1;
    }

    (void)c;
    int    rc = -1;
    char   old_pt[512] = {0}, new_pt[512] = {0};
    char   new_hashed[MF_BCRYPT_HASH_LEN] = {0};
    size_t old_len = sizeof(old_pt), new_len = sizeof(new_pt);

    if (auth_key_decrypt(cmd->old_password_enc, old_pt, &old_len) != 0 || old_len == 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to decrypt old password");
        goto cleanup;
    }

    if (auth_key_decrypt(cmd->new_password_enc, new_pt, &new_len) != 0 || new_len == 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to decrypt new password");
        goto cleanup;
    }

    char err[256];
    if (mf_auth_rule_validate_password((const char*)new_pt, err, sizeof(err)) != 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "New password must be at least 6 characters");
        goto cleanup;
    }

    if (strcmp((const char*)old_pt, (const char*)new_pt) == 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "New password must differ from old password");
        goto cleanup;
    }

    mf_user_t check = {0};
    if (mf_auth_repo_get_by_id(pool, cmd->user_id, &check) != 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Incorrect old password");
        goto cleanup;
    }

    mf_user_t full_user = {0};
    if (mf_auth_repo_find_by_username(pool, check.username, &full_user) != 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Incorrect old password");
        goto cleanup;
    }

    if (auth_usecase_verify_and_upgrade_password(
            NULL, 0, (const char*)old_pt, old_len, full_user.password_hash) != 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Incorrect old password");
        goto cleanup;
    }

    mf_auth_store_bcrypt_hash((const char*)new_pt, new_hashed);

    db_tx_scope_t scope;
    if (db_tx_scope_begin(pool, "mf_auth_change_pw", &scope) != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to start database transaction");
        goto cleanup;
    }
    if (mf_auth_repo_update_password(pool, cmd->user_id, new_hashed) != 0 ||
        mf_auth_repo_update_token_version(pool, cmd->user_id) != 0 ||
        db_tx_scope_commit(pool, &scope) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to update password");
        goto cleanup;
    }

    mf_auth_invalidate_user_jwt(cmd->user_id);
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "Password changed successfully");
    rc = 0;

cleanup:
    OPENSSL_cleanse(old_pt, sizeof(old_pt));
    OPENSSL_cleanse(new_pt, sizeof(new_pt));
    OPENSSL_cleanse(new_hashed, sizeof(new_hashed));
    return rc;
}

int
auth_usecase_logout(csilk_db_pool_t* pool, int64_t user_id, auth_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || user_id <= 0) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Unauthorized");
        return -1;
    }
    db_tx_scope_t scope;
    if (db_tx_scope_begin(pool, "mf_auth_logout", &scope) != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to revoke session");
        return -1;
    }
    if (mf_auth_repo_update_token_version(pool, user_id) != 0 ||
        db_tx_scope_commit(pool, &scope) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to revoke session");
        return -1;
    }
    mf_auth_invalidate_user_jwt(user_id);
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

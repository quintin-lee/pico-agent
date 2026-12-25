#include "application/auth/auth_internal.h"
#include "application/auth/usecases_2fa_priv.h"

int
auth_usecase_2fa_status(csilk_db_pool_t*       pool,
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
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Unauthorized");
        return -1;
    }

    int is_active = (user.totp_secret[0] != '\0') &&
                    (user.totp_enabled || (user.totp_backup_codes[0] != '\0' &&
                                           strcmp(user.totp_backup_codes, "[]") != 0));

    int backup_count = 0;
    if (user.totp_backup_codes[0] != '\0') {
        csilk_json_t* codes_json = csilk_json_parse(user.totp_backup_codes);
        if (codes_json && csilk_json_is_array(codes_json)) {
            backup_count = (int)csilk_json_array_size(codes_json);
        }
        if (codes_json) {
            csilk_json_free(codes_json);
        }
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_bool(resp, "enabled", is_active ? true : false);
    csilk_json_add_bool(resp, "has_backup_codes", backup_count > 0);
    csilk_json_add_int(resp, "backup_codes_count", backup_count);

    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_2fa_setup(csilk_db_pool_t*       pool,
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
    if (user.totp_enabled) {
        OPENSSL_cleanse(&user, sizeof(user));
        out_res->code = 1004;
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "2FA is already enabled; disable it first");
        return -1;
    }

    char secret[64];
    if (mf_totp_generate_secret(secret, sizeof(secret)) != 0) {
        OPENSSL_cleanse(&user, sizeof(user));
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to generate 2FA secret");
        return -1;
    }

    char encrypted_secret[256] = {0};
    if (mf_totp_secret_encrypt(user_id, secret, encrypted_secret, sizeof(encrypted_secret)) != 0) {
        OPENSSL_cleanse(secret, sizeof(secret));
        OPENSSL_cleanse(&user, sizeof(user));
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to encrypt 2FA secret");
        return -1;
    }

    if (mf_auth_repo_set_totp_secret(pool, user_id, encrypted_secret) != 0) {
        OPENSSL_cleanse(secret, sizeof(secret));
        OPENSSL_cleanse(encrypted_secret, sizeof(encrypted_secret));
        OPENSSL_cleanse(&user, sizeof(user));
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to save 2FA secret");
        return -1;
    }
    OPENSSL_cleanse(encrypted_secret, sizeof(encrypted_secret));

    const char* uname = user.username[0] ? user.username : "user";

    char otpauth[512];
    mf_totp_build_uri("pico-agent", uname, secret, otpauth, sizeof(otpauth));
    OPENSSL_cleanse(&user, sizeof(user));

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "secret", secret);
    csilk_json_add_string(resp, "otpauth_url", otpauth);
    OPENSSL_cleanse(secret, sizeof(secret));
    OPENSSL_cleanse(otpauth, sizeof(otpauth));

    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_2fa_enable(csilk_db_pool_t*        pool,
                        const enable_2fa_cmd_t* cmd,
                        csilk_json_t**          out_data,
                        auth_usecase_result_t*  out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    char clean[32] = {0};
    char digits[32] = {0};
    if (cmd && cmd->code) {
        usecases_2fa_priv_normalize_code(cmd->code, clean, digits, sizeof(clean));
    }

    if (!pool || !cmd || cmd->user_id <= 0 || strlen(digits) != 6) {
        out_res->code = 1002;
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "Please enter a 6-digit dynamic verification code");
        return -1;
    }

    mf_user_t user = {0};
    if (mf_auth_repo_get_by_id(pool, cmd->user_id, &user) != 0) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Unauthorized");
        return -1;
    }

    if (user.totp_enabled) {
        OPENSSL_cleanse(&user, sizeof(user));
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "2FA is already enabled");
        return -1;
    }

    if (!user.totp_secret[0]) {
        out_res->code = 1002;
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "Please generate a two-factor authentication secret first");
        return -1;
    }

    char plain_secret[128] = {0};
    if (mf_totp_secret_decrypt(user.id, user.totp_secret, plain_secret, sizeof(plain_secret)) != 0) {
        OPENSSL_cleanse(&user, sizeof(user));
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to decrypt 2FA secret");
        return -1;
    }

    uint64_t _ts_unused = 0;
    int64_t  matched_step = 0;
    bool     verified =
        usecases_2fa_priv_verify_lenient(plain_secret, digits, &_ts_unused, &matched_step);
    OPENSSL_cleanse(plain_secret, sizeof(plain_secret));
    OPENSSL_cleanse(&user, sizeof(user));
    if (!verified) {
        out_res->code = 1002;
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "Incorrect dynamic verification code (server time %llu); please calibrate your "
                 "clock and retry",
                 (unsigned long long)_ts_unused);
        return -1;
    }

    char backup_codes[8][16] = {{0}};
    if (mf_totp_generate_backup_codes(backup_codes) != 0) {
        OPENSSL_cleanse(backup_codes, sizeof(backup_codes));
        out_res->code = 500;
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "Failed to generate 2FA backup codes");
        return -1;
    }

    csilk_json_t* codes_arr = csilk_json_array();
    for (int i = 0; i < 8; i++) {
        csilk_json_array_append(codes_arr, csilk_json_string_new(backup_codes[i]));
    }
    size_t slen = 0;
    char*  codes_json = csilk_json_serialize(codes_arr, &slen);

    if (mf_auth_repo_enable_totp(pool, cmd->user_id, codes_json ? codes_json : "[]") != 0) {
        if (codes_json) {
            free(codes_json);
        }
        csilk_json_free(codes_arr);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to enable 2FA");
        return -1;
    }
    mf_auth_totp_replay_clear_user(pool, cmd->user_id);
    (void)usecases_2fa_priv_replay_consume_db(pool, cmd->user_id, matched_step);
    OPENSSL_cleanse(backup_codes, sizeof(backup_codes));
    if (codes_json) {
        free(codes_json);
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_array(resp, "backup_codes", codes_arr);

    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_2fa_disable(csilk_db_pool_t*         pool,
                         const disable_2fa_cmd_t* cmd,
                         csilk_ctx_t*             c,
                         auth_usecase_result_t*   out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !cmd || cmd->user_id <= 0) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Unauthorized");
        return -1;
    }

    mf_user_t user = {0};
    if (mf_auth_repo_get_by_id(pool, cmd->user_id, &user) != 0) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Unauthorized");
        return -1;
    }

    bool authenticated = false;

    /* 1. Verify the login password (plaintext or encrypted ciphertext) */
    char        pw_buf[256] = {0};
    const char* pwd = NULL;
    size_t      pwd_len = 0;
    mf_auth_decrypt_password_if_needed(
        c, cmd->password_enc, cmd->password, pw_buf, sizeof(pw_buf) - 1, &pwd, &pwd_len);

    if (pwd && pwd_len > 0 && user.password_hash[0]) {
        if (auth_usecase_verify_and_upgrade_password(
                pool, user.id, pwd, pwd_len, user.password_hash) == 0) {
            authenticated = true;
        }
    }

    /* 2. Or verify a currently valid 6-digit TOTP code (configured step tolerance + atomic DB unique constraint for replay prevention) */
    if (!authenticated && cmd->code && cmd->code[0] && user.totp_secret[0]) {
        char plain_secret[128] = {0};
        if (mf_totp_secret_decrypt(user.id, user.totp_secret, plain_secret, sizeof(plain_secret)) ==
            0) {
            uint64_t _ts_unused = 0;
            int64_t  matched_step = 0;
            if (usecases_2fa_priv_verify_lenient(
                    plain_secret, cmd->code, &_ts_unused, &matched_step) &&
                usecases_2fa_priv_replay_consume_db(pool, user.id, matched_step)) {
                authenticated = true;
            }
        }
        OPENSSL_cleanse(plain_secret, sizeof(plain_secret));
    }

    OPENSSL_cleanse(pw_buf, sizeof(pw_buf));
    OPENSSL_cleanse(&user, sizeof(user));

    if (!authenticated) {
        out_res->code = 1002;
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "Unlinking 2FA requires verifying the current password or a valid 6-digit dynamic "
                 "code");
        return -1;
    }

    db_tx_scope_t scope;
    if (db_tx_scope_begin(pool, "mf_2fa_disable", &scope) != 0) {
        out_res->code = 500;
        snprintf(
            out_res->message, sizeof(out_res->message), "Failed to start database transaction");
        return -1;
    }
    if (mf_auth_repo_disable_totp(pool, cmd->user_id) != 0 ||
        mf_auth_repo_update_token_version(pool, cmd->user_id) != 0 ||
        mf_auth_repo_revoke_all_refresh_tokens(pool, cmd->user_id, (int64_t)time(NULL)) != 0 ||
        db_tx_scope_commit(pool, &scope) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to unlink 2FA");
        return -1;
    }
    mf_auth_invalidate_user_jwt(cmd->user_id);
    mf_auth_totp_replay_clear_user(pool, cmd->user_id);
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

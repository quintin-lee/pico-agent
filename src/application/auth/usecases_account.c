#include "application/auth/auth_internal.h"

int
auth_usecase_me(csilk_db_pool_t*       pool,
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
auth_usecase_change_password(csilk_db_pool_t*             pool,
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
        snprintf(
            out_res->message, sizeof(out_res->message), "Old and new passwords must not be empty");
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
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "New password must be at least 6 characters");
        goto cleanup;
    }

    if (strcmp((const char*)old_pt, (const char*)new_pt) == 0) {
        out_res->code = 1002;
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "New password must differ from old password");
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
        snprintf(
            out_res->message, sizeof(out_res->message), "Failed to start database transaction");
        goto cleanup;
    }
    if (mf_auth_repo_update_password(pool, cmd->user_id, new_hashed) != 0 ||
        mf_auth_repo_update_token_version(pool, cmd->user_id) != 0 ||
        mf_auth_repo_revoke_all_refresh_tokens(pool, cmd->user_id, (int64_t)time(NULL)) != 0 ||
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
        mf_auth_repo_revoke_all_refresh_tokens(pool, user_id, (int64_t)time(NULL)) != 0 ||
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

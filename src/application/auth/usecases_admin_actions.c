#include "application/auth/auth_internal.h"
#include "application/auth/usecases_admin_priv.h"
#include "services/ai/memory/memory_sync.h"

int
auth_usecase_admin_update_user(csilk_db_pool_t*               pool,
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
        snprintf(
            out_res->message, sizeof(out_res->message), "Failed to start database transaction");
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
        if (mf_auth_repo_update_token_version(pool, cmd->target_user_id) != 0 ||
            mf_auth_repo_revoke_all_refresh_tokens(pool, cmd->target_user_id, (int64_t)time(NULL)) != 0) {
            db_tx_scope_rollback(pool, &scope);
            out_res->code = 500;
            snprintf(out_res->message, sizeof(out_res->message), "Failed to revoke user sessions");
            return -1;
        }
    }

    if (db_tx_scope_commit(pool, &scope) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 500;
        snprintf(
            out_res->message, sizeof(out_res->message), "Failed to commit user update transaction");
        return -1;
    }

    if ((changed_disabled && next_disabled) || changed_role) {
        mf_auth_invalidate_user_jwt(cmd->target_user_id);
    }

    if (out_data) {
        mf_user_t updated = {0};
        if (mf_auth_repo_get_by_id(pool, cmd->target_user_id, &updated) == 0) {
            *out_data = usecases_admin_priv_user_to_summary_json(&updated);
        }
    }

    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_admin_reset_password(csilk_db_pool_t*                  pool,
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
        snprintf(
            out_res->message, sizeof(out_res->message), "Failed to start database transaction");
        goto cleanup;
    }
    if (mf_auth_repo_update_password(pool, cmd->target_user_id, new_hashed) != 0 ||
        mf_auth_repo_update_token_version(pool, cmd->target_user_id) != 0 ||
        mf_auth_repo_revoke_all_refresh_tokens(pool, cmd->target_user_id, (int64_t)time(NULL)) != 0 ||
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
auth_usecase_admin_disable_2fa(csilk_db_pool_t*       pool,
                               int64_t                target_user_id,
                               auth_usecase_result_t* out_res)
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
        snprintf(
            out_res->message, sizeof(out_res->message), "Failed to start database transaction");
        return -1;
    }
    if (mf_auth_repo_disable_totp(pool, target_user_id) != 0 ||
        mf_auth_repo_update_token_version(pool, target_user_id) != 0 ||
        mf_auth_repo_revoke_all_refresh_tokens(pool, target_user_id, (int64_t)time(NULL)) != 0 ||
        db_tx_scope_commit(pool, &scope) != 0) {
        db_tx_scope_rollback(pool, &scope);
        out_res->code = 500;
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "Failed to disable user's two-factor authentication");
        return -1;
    }

    mf_auth_invalidate_user_jwt(target_user_id);
    mf_auth_totp_replay_clear_user(pool, target_user_id);
    out_res->code = 0;
    snprintf(out_res->message,
             sizeof(out_res->message),
             "Two-factor authentication disabled for this user");
    return 0;
}

int
auth_usecase_admin_delete_user(csilk_db_pool_t*       pool,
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
        snprintf(
            out_res->message, sizeof(out_res->message), "Failed to start database transaction");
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

#include "domain/auth/rules.h"
#include <openssl/crypto.h>
#include <stdio.h>
#include <string.h>

int
mf_auth_rule_validate_username(const char* username, char* err_buf, size_t err_len)
{
    if (!username || !username[0]) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "Username must not be empty");
        }
        return -1;
    }
    size_t len = strlen(username);
    if (len < 2) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "Username must be at least 2 characters");
        }
        return -1;
    }
    if (len > 64) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "Username must not exceed 64 characters");
        }
        return -1;
    }
    return 0;
}

int
mf_auth_rule_validate_password(const char* password, char* err_buf, size_t err_len)
{
    if (!password || !password[0]) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "Password must not be empty");
        }
        return -1;
    }
    size_t len = strlen(password);
    if (len < 6) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "Password must be at least 6 characters");
        }
        return -1;
    }
    if (len > 128) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "Password must not exceed 128 characters");
        }
        return -1;
    }
    return 0;
}

bool
mf_auth_rule_can_register(int existing_user_count, bool allow_registration)
{
    if (existing_user_count <= 0) {
        /* First-user bootstrap: registration must always be allowed regardless of configuration */
        return true;
    }
    return allow_registration;
}

bool
mf_auth_rule_verify_backup_code(char        backup_codes[16][16],
                                int         count,
                                const char* input_code,
                                int*        out_matched_index)
{
    if (!input_code || !input_code[0] || count <= 0) {
        return false;
    }

    size_t in_len = strlen(input_code);
    int    matched = -1;
    for (int i = 0; i < count; i++) {
        size_t code_len = strnlen(backup_codes[i], sizeof(backup_codes[i]));
        if (code_len > 0 && code_len == in_len &&
            CRYPTO_memcmp(backup_codes[i], input_code, code_len) == 0 && matched < 0) {
            matched = i;
        }
    }

    if (matched >= 0) {
        if (out_matched_index) {
            *out_matched_index = matched;
        }
        return true;
    }
    return false;
}

bool
mf_auth_rule_validate_user_id(int64_t user_id)
{
    return user_id > 0;
}

int
mf_auth_rule_validate_role(const char* role, char* err_buf, size_t err_len)
{
    if (!role || !role[0]) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "Role must not be empty");
        }
        return -1;
    }
    if (strcmp(role, "admin") != 0 && strcmp(role, "user") != 0) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "Invalid user role; only admin or user is supported");
        }
        return -1;
    }
    return 0;
}

int
mf_auth_rule_can_update_user(int64_t     actor_id,
                             int64_t     target_id,
                             bool        target_is_active_admin,
                             const char* new_role,
                             bool        new_disabled,
                             int         active_admin_count,
                             char*       err_buf,
                             size_t      err_len)
{
    if (actor_id <= 0 || target_id <= 0) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "Invalid user ID");
        }
        return -1;
    }

    if (new_role && mf_auth_rule_validate_role(new_role, err_buf, err_len) != 0) {
        return -1;
    }

    if (actor_id == target_id) {
        if (new_disabled) {
            if (err_buf && err_len) {
                snprintf(err_buf, err_len, "Cannot disable the currently logged-in administrator account");
            }
            return -1;
        }
        if (new_role && strcmp(new_role, "admin") != 0) {
            if (err_buf && err_len) {
                snprintf(err_buf, err_len, "Cannot remove administrator privileges from the currently logged-in account");
            }
            return -1;
        }
    }

    bool removing_active_admin =
        target_is_active_admin && (new_disabled || (new_role && strcmp(new_role, "admin") != 0));
    if (removing_active_admin && active_admin_count <= 1) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "The system must retain at least one active administrator account");
        }
        return -1;
    }

    return 0;
}

int
mf_auth_rule_can_delete_user(int64_t actor_id,
                             int64_t target_id,
                             bool    target_is_active_admin,
                             int     active_admin_count,
                             char*   err_buf,
                             size_t  err_len)
{
    if (actor_id <= 0 || target_id <= 0) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "Invalid user ID");
        }
        return -1;
    }

    if (actor_id == target_id) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "Cannot delete the currently logged-in administrator account");
        }
        return -1;
    }

    if (target_is_active_admin && active_admin_count <= 1) {
        if (err_buf && err_len) {
            snprintf(err_buf, err_len, "The system must retain at least one active administrator account");
        }
        return -1;
    }

    return 0;
}

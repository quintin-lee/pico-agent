#pragma once

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Validate username length and legality
 */
int mf_auth_rule_validate_username(const char* username, char* err_buf, size_t err_len);

/**
 * @brief Validate plaintext password length and security requirements (>= 6 characters)
 */
int mf_auth_rule_validate_password(const char* password, char* err_buf, size_t err_len);

/**
 * @brief Check whether the system currently allows open user registration
 * @param existing_user_count current number of users (0 means system initialization)
 * @param allow_registration whether system config allows subsequent registrations
 */
bool mf_auth_rule_can_register(int existing_user_count, bool allow_registration);

/**
 * @brief Validate whether a TOTP emergency backup recovery code matches and is valid
 */
bool mf_auth_rule_verify_backup_code(char        backup_codes[16][16],
                                     int         count,
                                     const char* input_code,
                                     int*        out_matched_index);

/**
 * @brief Validate that a JWT user Subject claim is a valid positive integer ID (sub > 0)
 */
bool mf_auth_rule_validate_user_id(int64_t user_id);

/**
 * @brief Validate that a user role is legal ('admin' or 'user')
 */
int mf_auth_rule_validate_role(const char* role, char* err_buf, size_t err_len);

/**
 * @brief Validate that an admin's update of a target user's role/disabled status follows safety rules
 * @param actor_id              administrator ID performing the operation
 * @param target_id             target user ID
 * @param target_is_active_admin whether the target user is currently an active administrator
 * @param new_role              target role (NULL means unchanged)
 * @param new_disabled          target disabled status
 * @param active_admin_count    total number of currently active administrators
 */
int mf_auth_rule_can_update_user(int64_t     actor_id,
                                 int64_t     target_id,
                                 bool        target_is_active_admin,
                                 const char* new_role,
                                 bool        new_disabled,
                                 int         active_admin_count,
                                 char*       err_buf,
                                 size_t      err_len);

/**
 * @brief Validate that an admin's deletion of a target user follows safety rules
 */
int mf_auth_rule_can_delete_user(int64_t actor_id,
                                 int64_t target_id,
                                 bool    target_is_active_admin,
                                 int     active_admin_count,
                                 char*   err_buf,
                                 size_t  err_len);

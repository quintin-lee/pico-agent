#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @enum ai_permission_level_t
 * @brief Permission level required by an operation/tool
 */
typedef enum {
    AI_PERM_READ = 0,     /**< read-only access */
    AI_PERM_WRITE = 1,    /**< normal write (add ledger entry, update tags, etc.) */
    AI_PERM_SENSITIVE = 2 /**< sensitive operation (large transfers, clearing assets, modifying credentials, etc.) */
} ai_permission_level_t;

/**
 * @enum ai_user_role_t
 * @brief User's own permission role
 */
typedef enum {
    AI_USER_ROLE_GUEST = 0,    /**< unauthenticated/guest (no permissions) */
    AI_USER_ROLE_VIEWER = 1,   /**< read-only visitor (READ only) */
    AI_USER_ROLE_STANDARD = 2, /**< regular user (READ, WRITE) */
    AI_USER_ROLE_ADMIN = 3     /**< administrator (READ, WRITE, SENSITIVE) */
} ai_user_role_t;

/**
 * @brief Get the permission level required by a given tool or operation
 */
ai_permission_level_t ai_permission_get_level(const char* tool_name);

/**
 * @brief Check whether a given user role satisfies a tool's required permission
 */
bool ai_permission_role_allows(ai_user_role_t user_role, ai_permission_level_t required_level);

/**
 * @brief Check whether a user context has the required execution permission
 * @param user_id user ID
 * @param required_level minimum required permission level
 * @return true allowed, false denied
 */
bool ai_permission_check(int64_t user_id, ai_permission_level_t required_level);

/**
 * @brief Get a user's role
 */
ai_user_role_t ai_permission_get_user_role(int64_t user_id);

/**
 * @brief Set a user's role at runtime (for tests or privileged authorization)
 */
void ai_permission_set_user_role(int64_t user_id, ai_user_role_t role);

#ifdef __cplusplus
}
#endif

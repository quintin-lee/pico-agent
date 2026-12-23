#pragma once

#include <stdint.h>
#include <stdbool.h>

/**
 * @brief User entity model (Domain User Entity)
 * @note Strictly forbidden to depend on any external DB, transport protocol or JSON framework
 */
typedef struct mf_user {
    int64_t id;
    char    username[64];
    char    password_hash[256];
    int64_t token_version;
    bool    totp_enabled;
    char    totp_secret[256];
    char    totp_backup_codes[1024];
    char    oauth_provider[32];
    char    role[16];
    bool    disabled;
    char    created_at[64];
    char    updated_at[64];
} mf_user_t;

/**
 * @brief Administrator user list summary entity (Domain User Summary)
 */
typedef struct mf_user_summary {
    int64_t id;
    char    username[64];
    char    role[16];
    bool    disabled;
    bool    totp_enabled;
    char    oauth_provider[32];
    char    created_at[64];
} mf_user_summary_t;

/**
 * @brief User management statistics summary
 */
typedef struct mf_user_stats {
    int64_t total_users;
    int64_t active_users;
    int64_t admin_users;
    int64_t active_admin_users;
    int64_t disabled_users;
} mf_user_stats_t;

/**
 * @brief TOTP two-factor configuration model
 */
typedef struct mf_totp_config {
    char secret[64];
    char otpauth_url[256];
    char backup_codes[16][16];
    int  backup_code_count;
} mf_totp_config_t;

/**
 * @brief Third-party user info for OAuth single sign-on
 */
typedef struct mf_oauth_user {
    char provider[32];
    char oauth_id[128];
    char username[64];
    char email[128];
} mf_oauth_user_t;

/**
 * @brief OAuth authorization state entity (with PKCE code_verifier, OIDC nonce and TTL)
 */
typedef struct mf_oauth_state {
    char    state[128];
    char    provider[32];
    char    code_verifier[128];
    char    nonce[128];
    int64_t expires_at;
    int64_t created_at;
} mf_oauth_state_t;

/**
 * @brief Mobile device-bound Refresh Token entity (V065)
 */
typedef struct mf_refresh_token {
    int64_t id;
    int64_t user_id;
    char    device_id[128];
    char    device_name[128];
    char    token_hash[65];
    int64_t token_version;
    int64_t expires_at;
    int64_t last_used_at;
    int64_t revoked_at;
    int64_t created_at;
} mf_refresh_token_t;

/**
 * @brief Device session view (for /api/auth/devices, excludes token_hash)
 */
typedef struct mf_device_session {
    int64_t id;
    char    device_id[128];
    char    device_name[128];
    int64_t last_used_at;
    int64_t created_at;
} mf_device_session_t;

#pragma once

#include <stdint.h>
#include <stdbool.h>

/**
 * @brief 用户实体模型 (Domain User Entity)
 * @note 严格禁止依赖任何外部 DB、传输协议或 JSON 框架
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
 * @brief 管理员用户列表摘要实体 (Domain User Summary)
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
 * @brief 用户管理统计摘要
 */
typedef struct mf_user_stats {
    int64_t total_users;
    int64_t active_users;
    int64_t admin_users;
    int64_t active_admin_users;
    int64_t disabled_users;
} mf_user_stats_t;

/**
 * @brief TOTP 双因子配置模型
 */
typedef struct mf_totp_config {
    char secret[64];
    char otpauth_url[256];
    char backup_codes[16][16];
    int  backup_code_count;
} mf_totp_config_t;

/**
 * @brief OAuth 单点登录第三方用户信息
 */
typedef struct mf_oauth_user {
    char provider[32];
    char oauth_id[128];
    char username[64];
    char email[128];
} mf_oauth_user_t;

/**
 * @brief OAuth 授权状态实体（带 PKCE code_verifier、OIDC nonce 与 TTL）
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
 * @brief 移动端设备绑定 Refresh Token 实体 (V065)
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
 * @brief 设备会话视图（用于 /api/auth/devices，不含 token_hash）
 */
typedef struct mf_device_session {
    int64_t id;
    char    device_id[128];
    char    device_name[128];
    int64_t last_used_at;
    int64_t created_at;
} mf_device_session_t;

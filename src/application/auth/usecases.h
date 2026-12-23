#pragma once
#include "common/pool_fwd.h"

#include "csilk/csilk.h"
#include "application/auth/commands.h"
#include "application/auth/dtos.h"

/**
 * @brief JWT invalidation callback function pointer (injected by upper layer/entry to avoid application layer depending backwards on middlewares)
 */
typedef void (*mf_auth_jwt_invalidator_fn)(int64_t user_id);

/**
 * @brief Register the JWT user cache invalidation callback
 */
void auth_usecase_set_jwt_invalidator(mf_auth_jwt_invalidator_fn fn);

int auth_usecase_register(csilk_db_pool_t*                      pool,
                          const register_user_cmd_t* cmd,
                          csilk_ctx_t*               c,
                          csilk_json_t**             out_data,
                          auth_usecase_result_t*     out_res);

int auth_usecase_login(csilk_db_pool_t*                   pool,
                       const login_user_cmd_t* cmd,
                       csilk_ctx_t*            c,
                       csilk_json_t**          out_data,
                       auth_usecase_result_t*  out_res);

int auth_usecase_me(csilk_db_pool_t*                  pool,
                    int64_t                user_id,
                    csilk_json_t**         out_data,
                    auth_usecase_result_t* out_res);

int auth_usecase_logout(csilk_db_pool_t* pool, int64_t user_id, auth_usecase_result_t* out_res);

int auth_usecase_change_password(csilk_db_pool_t*                        pool,
                                 const change_password_cmd_t* cmd,
                                 csilk_ctx_t*                 c,
                                 auth_usecase_result_t*       out_res);

int auth_usecase_2fa_status(csilk_db_pool_t*                  pool,
                            int64_t                user_id,
                            csilk_json_t**         out_data,
                            auth_usecase_result_t* out_res);

int auth_usecase_2fa_setup(csilk_db_pool_t*                  pool,
                           int64_t                user_id,
                           csilk_json_t**         out_data,
                           auth_usecase_result_t* out_res);

int auth_usecase_2fa_enable(csilk_db_pool_t*                   pool,
                            const enable_2fa_cmd_t* cmd,
                            csilk_json_t**          out_data,
                            auth_usecase_result_t*  out_res);

int auth_usecase_2fa_disable(csilk_db_pool_t*                    pool,
                             const disable_2fa_cmd_t* cmd,
                             csilk_ctx_t*             c,
                             auth_usecase_result_t*   out_res);

int auth_usecase_2fa_verify_login(csilk_db_pool_t*                         pool,
                                  const verify_2fa_login_cmd_t* cmd,
                                  csilk_json_t**                out_data,
                                  auth_usecase_result_t*        out_res);

int auth_usecase_oauth_providers(csilk_db_pool_t*                  pool,
                                 csilk_json_t**         out_data,
                                 auth_usecase_result_t* out_res);

int auth_usecase_oauth_callback(csilk_db_pool_t*                       pool,
                                const oauth_callback_cmd_t* cmd,
                                csilk_json_t**              out_data,
                                auth_usecase_result_t*      out_res);

int auth_usecase_mobile_biometric_register(csilk_db_pool_t*                                  pool,
                                           const mobile_biometric_register_cmd_t* cmd,
                                           csilk_json_t**                         out_data,
                                           auth_usecase_result_t*                 out_res);

int auth_usecase_mobile_refresh(csilk_db_pool_t*                       pool,
                                const mobile_refresh_cmd_t* cmd,
                                csilk_ctx_t*                c,
                                csilk_json_t**              out_data,
                                auth_usecase_result_t*      out_res);

int auth_usecase_mobile_biometric_revoke(csilk_db_pool_t*                                pool,
                                         const mobile_biometric_revoke_cmd_t* cmd,
                                         auth_usecase_result_t*               out_res);

/* ── Cross-device login (Web / Tauri desktop) ────────────────────────────── */

/**
 * @brief Append a device-bound refresh token field to an existing token response
 * @param out_data login/ticket-exchange data object (the function adds fields to it)
 */
int auth_usecase_issue_refresh_token(csilk_db_pool_t* pool,
                                     int64_t          user_id,
                                     const char*      device_id,
                                     const char*      device_name,
                                     int64_t          token_version,
                                     csilk_json_t*    out_data);

/**
 * @brief Generate a one-time login ticket (called while already logged in)
 */
int auth_usecase_device_ticket_create(csilk_db_pool_t*       pool,
                                      int64_t                user_id,
                                      csilk_json_t**         out_data,
                                      auth_usecase_result_t* out_res);

/**
 * @brief Exchange a one-time ticket and issue JWT + refresh token (no password required)
 */
int auth_usecase_device_ticket_exchange(csilk_db_pool_t*                       pool,
                                        const device_ticket_exchange_cmd_t* cmd,
                                        csilk_ctx_t*                        c,
                                        csilk_json_t**                      out_data,
                                        auth_usecase_result_t*              out_res);

/**
 * @brief Generic refresh (same semantics as mobile refresh, for Web/desktop)
 */
int auth_usecase_refresh(csilk_db_pool_t*       pool,
                         const mobile_refresh_cmd_t* cmd,
                         csilk_ctx_t*            c,
                         csilk_json_t**          out_data,
                         auth_usecase_result_t*  out_res);

/**
 * @brief List device sessions of the current user
 */
int auth_usecase_devices_list(csilk_db_pool_t*       pool,
                              int64_t                user_id,
                              csilk_json_t**         out_data,
                              auth_usecase_result_t* out_res);

/**
 * @brief Revoke a single device session (does not affect other devices)
 */
int auth_usecase_device_revoke(csilk_db_pool_t*             pool,
                               const device_revoke_cmd_t* cmd,
                               auth_usecase_result_t*     out_res);

/**
 * @brief Validate an OIDC ID Token (claim checks + optional JWKS RS256/ES256 signature verification + optional nonce check) and extract sub and username
 * @return 0 on success; -1 on failure
 */
int auth_oidc_verify_id_token_ex(const char* id_token,
                                 const char* expected_client_id,
                                 const char* expected_issuer,
                                 const char* expected_nonce,
                                 const char* jwks_json,
                                 int64_t     now_ts,
                                 char*       out_sub,
                                 size_t      sub_cap,
                                 char*       out_username,
                                 size_t      un_cap);

/**
 * @brief Validate an OIDC ID Token (claim checks + optional JWKS RS256/ES256 signature verification) and extract sub and username
 * @return 0 on success; -1 on failure
 */
int auth_oidc_verify_id_token(const char* id_token,
                              const char* expected_client_id,
                              const char* expected_issuer,
                              const char* jwks_json,
                              int64_t     now_ts,
                              char*       out_sub,
                              size_t      sub_cap,
                              char*       out_username,
                              size_t      un_cap);

/**
 * @brief Re-freeze the OAuth mock switch (for tests only)
 * @note The mock switch is frozen once at startup from PICO_AGENT_TEST_OAUTH_MOCK;
 *       this function lets tests re-freeze it after changing the environment variable to simulate different startup environments.
 */
void auth_oauth_mock_reset(void);

/**
 * @brief Check whether a given user is the instance administrator (earliest registered account)
 */
int auth_usecase_is_instance_admin(csilk_db_pool_t* pool, int64_t user_id);

/**
 * @brief Get the instance administrator user ID
 */
int64_t auth_usecase_get_instance_admin_id(csilk_db_pool_t* pool);

/**
 * @brief Get the total number of registered users
 */
int auth_usecase_user_count(csilk_db_pool_t* pool);

/**
 * @brief Verify a login password and transparently upgrade legacy csilk < v1.2.0 hashes to the current bcrypt hash on match
 * @param pool         database connection pool (may be NULL; when pool != NULL and user_id > 0, writes back the upgraded hash)
 * @param user_id      user ID
 * @param password     plaintext password
 * @param password_len plaintext password length in bytes
 * @param stored_hash  bcrypt hash stored in the database
 * @return 0 on success; -1 on mismatch or invalid parameters
 */
int auth_usecase_verify_and_upgrade_password(csilk_db_pool_t*       pool,
                                             int64_t     user_id,
                                             const char* password,
                                             size_t      password_len,
                                             const char* stored_hash);

/**
 * @brief Get the cumulative count of dummy bcrypt checks triggered by login attempts for non-existent users (for tests/observability)
 */
uint64_t auth_usecase_dummy_bcrypt_count(void);

/**
 * @brief Create the administrator account and seed default data at first initialization (within a transaction)
 */
int auth_usecase_setup_first_admin(csilk_db_pool_t*                  pool,
                                   csilk_ctx_t*           c,
                                   const char*            username,
                                   const char*            password_enc,
                                   csilk_json_t**         out_data,
                                   auth_usecase_result_t* out_res);

/**
 * @brief Administrator paginated query of users and statistics
 */
int auth_usecase_admin_list_users(csilk_db_pool_t*                         pool,
                                  const admin_list_users_cmd_t* cmd,
                                  csilk_json_t**                out_data,
                                  auth_usecase_result_t*        out_res);

/**
 * @brief Administrator creates a new user and initializes base data
 */
int auth_usecase_admin_create_user(csilk_db_pool_t*                          pool,
                                   const admin_create_user_cmd_t* cmd,
                                   csilk_ctx_t*                   c,
                                   csilk_json_t**                 out_data,
                                   auth_usecase_result_t*         out_res);

/**
 * @brief Administrator updates a user's role or enabled/disabled status
 */
int auth_usecase_admin_update_user(csilk_db_pool_t*                          pool,
                                   const admin_update_user_cmd_t* cmd,
                                   csilk_json_t**                 out_data,
                                   auth_usecase_result_t*         out_res);

/**
 * @brief Administrator resets a user's password and revokes their existing login sessions
 */
int auth_usecase_admin_reset_password(csilk_db_pool_t*                             pool,
                                      const admin_reset_password_cmd_t* cmd,
                                      csilk_ctx_t*                      c,
                                      auth_usecase_result_t*            out_res);

/**
 * @brief Administrator disables two-factor authentication (2FA) for a user
 */
int
auth_usecase_admin_disable_2fa(csilk_db_pool_t* pool, int64_t target_user_id, auth_usecase_result_t* out_res);

/**
 * @brief Administrator deletes a user and cascade-cleans their business data
 */
int auth_usecase_admin_delete_user(csilk_db_pool_t*                  pool,
                                   int64_t                actor_user_id,
                                   int64_t                target_user_id,
                                   auth_usecase_result_t* out_res);

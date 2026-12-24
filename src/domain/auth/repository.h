#pragma once
#include "common/pool_fwd.h"

#include <stdint.h>
#include <stddef.h>
#include "domain/auth/entity.h"

/**
 * @brief Authentication and user repository abstract contract interface (Domain Auth Repository Contract)
 * @note Pure C contract; strictly forbidden to return JSON nodes or write SQL directly
 */

int mf_auth_repo_find_by_username(csilk_db_pool_t* pool, const char* username, mf_user_t* out_user);

int mf_auth_repo_get_by_id(csilk_db_pool_t* pool, int64_t user_id, mf_user_t* out_user);

int
mf_auth_repo_create(csilk_db_pool_t* pool, const char* username, const char* password_hash, int64_t* out_id);

int mf_auth_repo_create_with_role(
    csilk_db_pool_t* pool, const char* username, const char* password_hash, const char* role, int64_t* out_id);

int mf_auth_repo_update_password(csilk_db_pool_t* pool, int64_t user_id, const char* password_hash);

int mf_auth_repo_update_token_version(csilk_db_pool_t* pool, int64_t user_id);

int mf_auth_repo_set_totp_secret(csilk_db_pool_t* pool, int64_t user_id, const char* secret);

int mf_auth_repo_enable_totp(csilk_db_pool_t* pool, int64_t user_id, const char* backup_codes_json);

int mf_auth_repo_disable_totp(csilk_db_pool_t* pool, int64_t user_id);

int mf_auth_repo_update_backup_codes(csilk_db_pool_t* pool, int64_t user_id, const char* backup_codes_json);

int mf_auth_repo_cas_backup_codes(csilk_db_pool_t*       pool,
                                  int64_t     user_id,
                                  const char* expected_backup_codes_json,
                                  const char* next_backup_codes_json);

int mf_auth_repo_count(csilk_db_pool_t* pool);

int mf_auth_repo_is_initialized(csilk_db_pool_t* pool);

/**
 * @brief Get the instance administrator user ID
 * @note Instance administrator = earliest registered account (MIN(id)). Returns 0 when no users exist.
 * @return int64_t administrator user_id (0 if uninitialized)
 */
int64_t mf_auth_repo_get_instance_admin_id(csilk_db_pool_t* pool);

/**
 * @brief Check whether a user is the instance administrator
 * @note Instance administrator = earliest registered account (first user created by /system/setup). Instance-wide
 *       shared resources such as global AI config may only be modified by the administrator; conservatively returns 0
 *       (deny) on invalid parameters or query failure.
 * @return int 1 is administrator; 0 is not
 */
int mf_auth_repo_is_instance_admin(csilk_db_pool_t* pool, int64_t user_id);

int mf_auth_repo_find_by_oauth(csilk_db_pool_t*       pool,
                               const char* provider,
                               const char* oauth_id,
                               mf_user_t*  out_user);

int mf_auth_repo_create_oauth(
    csilk_db_pool_t* pool, const char* username, const char* provider, const char* oauth_id, int64_t* out_id);

/**
 * @brief Paginated user list query (for the admin user management panel)
 * @param disabled_filter -1 all, 0 enabled only, 1 disabled only
 * @note Caller is responsible for free() on *out_items
 */
int mf_auth_repo_list_users(csilk_db_pool_t*               pool,
                            int64_t             page,
                            int64_t             page_size,
                            const char*         keyword,
                            const char*         role_filter,
                            int                 disabled_filter,
                            mf_user_summary_t** out_items,
                            int*                out_count,
                            int64_t*            out_total);

/**
 * @brief Get system user overview statistics (total / active / admins / disabled)
 */
int mf_auth_repo_get_user_stats(csilk_db_pool_t* pool, mf_user_stats_t* out_stats);

/**
 * @brief Update a user's role ('admin' | 'user')
 */
int mf_auth_repo_update_role(csilk_db_pool_t* pool, int64_t user_id, const char* role);

/**
 * @brief Set a user's enabled/disabled status
 */
int mf_auth_repo_set_disabled(csilk_db_pool_t* pool, int64_t user_id, bool disabled);

/**
 * @brief Count currently active administrators
 */
int mf_auth_repo_count_active_admins(csilk_db_pool_t* pool);

/**
 * @brief Cascade-delete a user and all their business data (within a transaction)
 */
int mf_auth_repo_delete_user_cascade(csilk_db_pool_t* pool, int64_t user_id);

/**
 * @brief Cascade-delete a user and all their business data, returning conflict or failure details
 *
 * @return 0 success, -2 cross-user business conflict blocked, -3 user not found, -1 database error
 */
int
mf_auth_repo_delete_user_cascade_ex(csilk_db_pool_t* pool, int64_t user_id, char* out_err, size_t out_err_sz);

/**
 * @brief Create or overwrite a mobile Refresh Token record for a given device (revoke old one first for same user+device)
 */
int mf_auth_repo_create_refresh_token(csilk_db_pool_t*       pool,
                                      int64_t     user_id,
                                      const char* device_id,
                                      const char* device_name,
                                      const char* token_hash,
                                      int64_t     token_version,
                                      int64_t     expires_at,
                                      int64_t     now_ts);

/**
 * @brief Look up an unrevoked Refresh Token record by token_hash
 * @return 0 found; -1 not found or database error
 */
int mf_auth_repo_find_refresh_token_by_hash(csilk_db_pool_t*               pool,
                                            const char*         token_hash,
                                            mf_refresh_token_t* out_record);

/**
 * @brief Atomically rotate a Refresh Token (CAS check on old token_hash and unrevoked, update to new hash and expiry)
 * @return 0 rotated; -2 concurrent conflict/revoked; -1 database error
 */
int mf_auth_repo_rotate_refresh_token(csilk_db_pool_t*       pool,
                                      int64_t     record_id,
                                      const char* old_token_hash,
                                      const char* new_token_hash,
                                      int64_t     new_expires_at,
                                      int64_t     now_ts);

/**
 * @brief Revoke the Refresh Token of a specified user on a specified device
 */
int mf_auth_repo_revoke_refresh_token_by_device(csilk_db_pool_t*       pool,
                                                int64_t     user_id,
                                                const char* device_id,
                                                int64_t     now_ts);

/**
 * @brief Revoke all Refresh Tokens of a specified user
 */
int mf_auth_repo_revoke_all_refresh_tokens(csilk_db_pool_t* pool, int64_t user_id, int64_t now_ts);

/**
 * @brief Persist a one-time OAuth state with PKCE code_verifier, OIDC nonce and TTL
 * @return 0 on success; -1 on failure
 */
int mf_auth_repo_oauth_state_create(csilk_db_pool_t*       pool,
                                    const char* state,
                                    const char* provider,
                                    const char* code_verifier,
                                    const char* nonce,
                                    int64_t     expires_at,
                                    int64_t     now_ts);

/**
 * @brief Atomically delete and validate an OAuth state against its provider
 * @return 0 consumed successfully and not expired; -2 consumed but expired; -1 missing, replay, provider mismatch or DB error
 */
int mf_auth_repo_oauth_state_consume(csilk_db_pool_t*             pool,
                                     const char*       state,
                                     const char*       provider,
                                     int64_t           now_ts,
                                     mf_oauth_state_t* out_state);

/**
 * @brief Atomically consume a TOTP time step via DB unique constraint (user_id, time_step) and clean up expired windows
 * @return 0 consumed; 1 already consumed (replay); -1 invalid parameters or DB error
 */
int mf_auth_repo_totp_consume_step(
    csilk_db_pool_t* pool, int64_t user_id, int64_t time_step, int64_t expires_at, int64_t now_ts);

/**
 * @brief Clear consumed TOTP time-step records for a user (called on 2FA enable/disable/account deletion)
 */
int mf_auth_repo_totp_clear_user_steps(csilk_db_pool_t* pool, int64_t user_id);

/* ── Cross-device login tickets and device sessions (auth_device_tickets) ─── */

/**
 * @brief Create a one-time device login ticket
 */
int mf_auth_repo_create_device_ticket(csilk_db_pool_t* pool,
                                      int64_t          user_id,
                                      const char*      token_hash,
                                      int64_t          token_version,
                                      int64_t          expires_at,
                                      int64_t          now_ts);

/**
 * @brief Atomically consume a one-time ticket (succeeds only if unused and unexpired, sets used_at on success)
 * @return 0 success; -1 missing/used/expired/DB error
 */
int mf_auth_repo_consume_device_ticket(csilk_db_pool_t* pool,
                                       const char*      token_hash,
                                       int64_t          now_ts,
                                       int64_t*         out_user_id,
                                       int64_t*         out_token_version);

/**
 * @brief List a user's unrevoked Refresh Token sessions (excluding token_hash)
 * @return 0 success; -1 DB error
 */
int mf_auth_repo_list_device_sessions(csilk_db_pool_t*     pool,
                                      int64_t              user_id,
                                      int64_t              now_ts,
                                      mf_device_session_t* out_items,
                                      size_t               cap,
                                      size_t*              out_count);

/**
 * @brief Revoke a single device session of a specified user by record id
 */
int mf_auth_repo_revoke_refresh_token_by_id(csilk_db_pool_t* pool,
                                            int64_t          user_id,
                                            int64_t          record_id,
                                            int64_t          now_ts);

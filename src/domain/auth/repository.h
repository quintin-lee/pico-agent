#pragma once
#include "common/pool_fwd.h"

#include <stdint.h>
#include <stddef.h>
#include "domain/auth/entity.h"

/**
 * @brief 认证与用户仓储抽象契约接口 (Domain Auth Repository Contract)
 * @note 纯 C 契约，严格禁止返回 JSON 节点或直接编写 SQL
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
 * @brief 获取实例管理员用户 ID
 * @note 实例管理员 = 最早注册的账号（MIN(id)）。无用户时返回 0。
 * @return int64_t 管理员 user_id（未初始化返回 0）
 */
int64_t mf_auth_repo_get_instance_admin_id(csilk_db_pool_t* pool);

/**
 * @brief 判断用户是否为实例管理员
 * @note 实例管理员 = 最早注册的账号（/system/setup 创建的首个用户）。AI 全局配置等
 *       实例级共享资源仅允许管理员改写；参数非法或查询失败时保守返回 0（拒绝）。
 * @return int 1 是管理员；0 否
 */
int mf_auth_repo_is_instance_admin(csilk_db_pool_t* pool, int64_t user_id);

int mf_auth_repo_find_by_oauth(csilk_db_pool_t*       pool,
                               const char* provider,
                               const char* oauth_id,
                               mf_user_t*  out_user);

int mf_auth_repo_create_oauth(
    csilk_db_pool_t* pool, const char* username, const char* provider, const char* oauth_id, int64_t* out_id);

/**
 * @brief 分页查询用户列表（供管理员用户管理面板使用）
 * @param disabled_filter -1 全部，0 仅启用，1 仅禁用
 * @note 调用方负责对 *out_items 执行 free()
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
 * @brief 统计系统用户概况（总数 / 活跃 / 管理员 / 已禁用）
 */
int mf_auth_repo_get_user_stats(csilk_db_pool_t* pool, mf_user_stats_t* out_stats);

/**
 * @brief 更新用户角色 ('admin' | 'user')
 */
int mf_auth_repo_update_role(csilk_db_pool_t* pool, int64_t user_id, const char* role);

/**
 * @brief 设置用户启用/禁用状态
 */
int mf_auth_repo_set_disabled(csilk_db_pool_t* pool, int64_t user_id, bool disabled);

/**
 * @brief 统计当前启用中的管理员总数
 */
int mf_auth_repo_count_active_admins(csilk_db_pool_t* pool);

/**
 * @brief 级联删除用户及其全部业务数据（在事务中执行）
 */
int mf_auth_repo_delete_user_cascade(csilk_db_pool_t* pool, int64_t user_id);

/**
 * @brief 级联删除用户及其全部业务数据，并返回冲突或失败详情
 *
 * @return 0 成功，-2 共享账本/跨用户业务冲突拦截，-3 用户不存在，-1 数据库错误
 */
int
mf_auth_repo_delete_user_cascade_ex(csilk_db_pool_t* pool, int64_t user_id, char* out_err, size_t out_err_sz);

/**
 * @brief 创建或覆盖指定设备的移动端 Refresh Token 记录（同一用户+设备先吊销旧记录）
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
 * @brief 根据 token_hash 查询未吊销的 Refresh Token 记录
 * @return 0 找到；-1 未找到或数据库错误
 */
int mf_auth_repo_find_refresh_token_by_hash(csilk_db_pool_t*               pool,
                                            const char*         token_hash,
                                            mf_refresh_token_t* out_record);

/**
 * @brief 原子轮换 Refresh Token（CAS 校验旧 token_hash 且未吊销，更新为新 hash 与新过期时间）
 * @return 0 轮换成功；-2 并发冲突/已吊销；-1 数据库错误
 */
int mf_auth_repo_rotate_refresh_token(csilk_db_pool_t*       pool,
                                      int64_t     record_id,
                                      const char* old_token_hash,
                                      const char* new_token_hash,
                                      int64_t     new_expires_at,
                                      int64_t     now_ts);

/**
 * @brief 吊销指定用户在指定设备上的 Refresh Token
 */
int mf_auth_repo_revoke_refresh_token_by_device(csilk_db_pool_t*       pool,
                                                int64_t     user_id,
                                                const char* device_id,
                                                int64_t     now_ts);

/**
 * @brief 吊销指定用户的所有 Refresh Token
 */
int mf_auth_repo_revoke_all_refresh_tokens(csilk_db_pool_t* pool, int64_t user_id, int64_t now_ts);

/**
 * @brief 持久化一条带 PKCE code_verifier、OIDC nonce 和 TTL 的一次性 OAuth state
 * @return 0 成功；-1 失败
 */
int mf_auth_repo_oauth_state_create(csilk_db_pool_t*       pool,
                                    const char* state,
                                    const char* provider,
                                    const char* code_verifier,
                                    const char* nonce,
                                    int64_t     expires_at,
                                    int64_t     now_ts);

/**
 * @brief 原子删除并校验 OAuth state 与 provider
 * @return 0 消费成功且未过期；-2 已被消费但已过期；-1 不存在、重放、provider 不匹配或 DB 错误
 */
int mf_auth_repo_oauth_state_consume(csilk_db_pool_t*             pool,
                                     const char*       state,
                                     const char*       provider,
                                     int64_t           now_ts,
                                     mf_oauth_state_t* out_state);

/**
 * @brief 通过数据库唯一约束 (user_id, time_step) 原子消费 TOTP 时间步并清理过期窗口
 * @return 0 成功消费；1 已消费（重放）；-1 参数非法或 DB 错误
 */
int mf_auth_repo_totp_consume_step(
    csilk_db_pool_t* pool, int64_t user_id, int64_t time_step, int64_t expires_at, int64_t now_ts);

/**
 * @brief 清除指定用户的 TOTP 已消费时间步记录（2FA 启用/停用/删号时调用）
 */
int mf_auth_repo_totp_clear_user_steps(csilk_db_pool_t* pool, int64_t user_id);

/* ── 跨端登录票据与设备会话（V019） ───────────────────────────────── */

/**
 * @brief 创建一次性设备登录票据
 */
int mf_auth_repo_create_device_ticket(csilk_db_pool_t* pool,
                                      int64_t          user_id,
                                      const char*      token_hash,
                                      int64_t          token_version,
                                      int64_t          expires_at,
                                      int64_t          now_ts);

/**
 * @brief 原子消费一次性票据（未使用且未过期才成功，成功后写入 used_at）
 * @return 0 成功；-1 不存在/已用/已过期/DB 错误
 */
int mf_auth_repo_consume_device_ticket(csilk_db_pool_t* pool,
                                       const char*      token_hash,
                                       int64_t          now_ts,
                                       int64_t*         out_user_id,
                                       int64_t*         out_token_version);

/**
 * @brief 列出用户未吊销的 Refresh Token 会话（不含 token_hash）
 * @return 0 成功；-1 DB 错误
 */
int mf_auth_repo_list_device_sessions(csilk_db_pool_t*     pool,
                                      int64_t              user_id,
                                      int64_t              now_ts,
                                      mf_device_session_t* out_items,
                                      size_t               cap,
                                      size_t*              out_count);

/**
 * @brief 按记录 id 吊销指定用户的单个设备会话
 */
int mf_auth_repo_revoke_refresh_token_by_id(csilk_db_pool_t* pool,
                                            int64_t          user_id,
                                            int64_t          record_id,
                                            int64_t          now_ts);

#pragma once
#include "common/pool_fwd.h"

#include "csilk/csilk.h"
#include "application/auth/commands.h"
#include "application/auth/dtos.h"

/**
 * @brief JWT 用户态失效回调函数指针（由上层/入口装配注入，避免 application 层反向依赖 middlewares）
 */
typedef void (*mf_auth_jwt_invalidator_fn)(int64_t user_id);

/**
 * @brief 注册 JWT 用户缓存失效回调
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

/* ── 跨端登录（Web / Tauri 桌面端） ───────────────────────────────── */

/**
 * @brief 给已有令牌响应追加设备绑定的 refresh token 字段
 * @param out_data 登录/ticket 兑换的 data 对象（函数会向其中加字段）
 */
int auth_usecase_issue_refresh_token(csilk_db_pool_t* pool,
                                     int64_t          user_id,
                                     const char*      device_id,
                                     const char*      device_name,
                                     int64_t          token_version,
                                     csilk_json_t*    out_data);

/**
 * @brief 生成一次性登录票据（已登录调用）
 */
int auth_usecase_device_ticket_create(csilk_db_pool_t*       pool,
                                      int64_t                user_id,
                                      csilk_json_t**         out_data,
                                      auth_usecase_result_t* out_res);

/**
 * @brief 兑换一次性票据，签发 JWT + refresh token（无需密码）
 */
int auth_usecase_device_ticket_exchange(csilk_db_pool_t*                       pool,
                                        const device_ticket_exchange_cmd_t* cmd,
                                        csilk_ctx_t*                        c,
                                        csilk_json_t**                      out_data,
                                        auth_usecase_result_t*              out_res);

/**
 * @brief 通用 refresh（与 mobile refresh 同语义，供 Web/桌面端使用）
 */
int auth_usecase_refresh(csilk_db_pool_t*       pool,
                         const mobile_refresh_cmd_t* cmd,
                         csilk_ctx_t*            c,
                         csilk_json_t**          out_data,
                         auth_usecase_result_t*  out_res);

/**
 * @brief 列出当前用户的设备会话
 */
int auth_usecase_devices_list(csilk_db_pool_t*       pool,
                              int64_t                user_id,
                              csilk_json_t**         out_data,
                              auth_usecase_result_t* out_res);

/**
 * @brief 吊销单个设备会话（不影响其他设备）
 */
int auth_usecase_device_revoke(csilk_db_pool_t*             pool,
                               const device_revoke_cmd_t* cmd,
                               auth_usecase_result_t*     out_res);

/**
 * @brief 校验 OIDC ID Token（声明检查 + 可选 JWKS RS256/ES256 验签 + 可选 nonce 校验）并提取 sub 与用户名
 * @return 0 校验通过；-1 校验失败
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
 * @brief 校验 OIDC ID Token（声明检查 + 可选 JWKS RS256/ES256 验签）并提取 sub 与用户名
 * @return 0 校验通过；-1 校验失败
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
 * @brief 重新固化 OAuth mock 开关（仅测试使用）
 * @note mock 开关在启动期从 MINEFOLIO_TEST_OAUTH_MOCK 固化一次；
 *       该函数供测试在改变环境变量后重新固化，模拟不同启动环境。
 */
void auth_oauth_mock_reset(void);

/**
 * @brief 判断指定用户是否为实例管理员（最早注册账号）
 */
int auth_usecase_is_instance_admin(csilk_db_pool_t* pool, int64_t user_id);

/**
 * @brief 获取实例管理员用户 ID
 */
int64_t auth_usecase_get_instance_admin_id(csilk_db_pool_t* pool);

/**
 * @brief 获取系统已注册用户总数
 */
int auth_usecase_user_count(csilk_db_pool_t* pool);

/**
 * @brief 验证登录密码，并在匹配 csilk < v1.2.0 遗留哈希时透明升级为当前 bcrypt 哈希
 * @param pool         数据库连接池（可为 NULL；当 pool != NULL 且 user_id > 0 时回写升级后哈希）
 * @param user_id      用户 ID
 * @param password     明文密码
 * @param password_len 明文密码字节长度
 * @param stored_hash  数据库存储的 bcrypt 哈希
 * @return 0 验证通过；-1 不匹配或参数非法
 */
int auth_usecase_verify_and_upgrade_password(csilk_db_pool_t*       pool,
                                             int64_t     user_id,
                                             const char* password,
                                             size_t      password_len,
                                             const char* stored_hash);

/**
 * @brief 获取不存在用户登录触发 dummy bcrypt 校验的累计次数（仅测试/可观测使用）
 */
uint64_t auth_usecase_dummy_bcrypt_count(void);

/**
 * @brief 首次初始化创建管理员账号并播种默认数据（事务内完成）
 */
int auth_usecase_setup_first_admin(csilk_db_pool_t*                  pool,
                                   csilk_ctx_t*           c,
                                   const char*            username,
                                   const char*            password_enc,
                                   csilk_json_t**         out_data,
                                   auth_usecase_result_t* out_res);

/**
 * @brief 管理员分页查询用户列表与统计信息
 */
int auth_usecase_admin_list_users(csilk_db_pool_t*                         pool,
                                  const admin_list_users_cmd_t* cmd,
                                  csilk_json_t**                out_data,
                                  auth_usecase_result_t*        out_res);

/**
 * @brief 管理员创建新用户并初始化默认账本与基础数据
 */
int auth_usecase_admin_create_user(csilk_db_pool_t*                          pool,
                                   const admin_create_user_cmd_t* cmd,
                                   csilk_ctx_t*                   c,
                                   csilk_json_t**                 out_data,
                                   auth_usecase_result_t*         out_res);

/**
 * @brief 管理员更新用户角色或启用/禁用状态
 */
int auth_usecase_admin_update_user(csilk_db_pool_t*                          pool,
                                   const admin_update_user_cmd_t* cmd,
                                   csilk_json_t**                 out_data,
                                   auth_usecase_result_t*         out_res);

/**
 * @brief 管理员重置指定用户密码并吊销其现有登录态
 */
int auth_usecase_admin_reset_password(csilk_db_pool_t*                             pool,
                                      const admin_reset_password_cmd_t* cmd,
                                      csilk_ctx_t*                      c,
                                      auth_usecase_result_t*            out_res);

/**
 * @brief 管理员关闭指定用户的两步验证 (2FA)
 */
int
auth_usecase_admin_disable_2fa(csilk_db_pool_t* pool, int64_t target_user_id, auth_usecase_result_t* out_res);

/**
 * @brief 管理员删除指定用户并级联清理其业务数据
 */
int auth_usecase_admin_delete_user(csilk_db_pool_t*                  pool,
                                   int64_t                actor_user_id,
                                   int64_t                target_user_id,
                                   auth_usecase_result_t* out_res);

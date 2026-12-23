#pragma once

/**
 * @file jwt.h
 * @brief JWT 令牌生成与用户信息提取工具接口
 *
 * 提供基于环境变量 PICO_AGENT_JWT_SECRET 的 HS256 JWT Token 签发，
 * 以及从已认证请求上下文中提取 user_id 的快捷函数。
 */

#include "csilk/csilk.h"
#include "csilk/middleware/jwt.h"

/** 默认 Web/PC 端 Access Token 有效期：24 小时（86400 秒） */
#define MF_JWT_DEFAULT_TTL_SEC 86400

/** 移动端指纹/生物识别 Refresh Token 有效期：30 天（2592000 秒） */
#define MF_MOBILE_REFRESH_TTL_SEC 2592000

/**
 * @brief 为指定用户与版本号生成已签名的 JWT 认证令牌（默认 24 小时有效）
 *
 * 构建包含 sub (用户ID)、iat (签发时间戳)、exp (过期时间戳)、以及 v (Token版本号，用于批量失效控制)
 * 的 JSON 载荷，使用环境变量 PICO_AGENT_JWT_SECRET 通过 HS256 算法生成 JWT 字符串。
 *
 * @param[in,out] c csilk HTTP 上下文指针，不可为 NULL
 * @param[in] user_id 目标用户主键 ID
 * @param[in] token_version 当前用户的 Token 版本号（来自 users.token_version）
 *
 * @return char* 堆分配的 JWT 字符串；若密钥未配置或生成失败则返回 NULL
 *
 * @note 内存所有权：返回的字符串由堆内存分配，调用方在不需要时必须调用 free() 释放。
 * @note 线程安全性：线程安全（依赖环境变量只读访问与 csilk 加密库）。
 */
char* jwt_generate_token(csilk_ctx_t* c, int64_t user_id, int token_version);

/**
 * @brief 为指定用户与版本号生成指定有效期的 JWT 认证令牌
 *
 * @param[in,out] c csilk HTTP 上下文指针，可为 NULL
 * @param[in] user_id 目标用户主键 ID
 * @param[in] token_version 当前用户的 Token 版本号
 * @param[in] expire_sec 有效期秒数（<=0 时回退为 MF_JWT_DEFAULT_TTL_SEC）
 *
 * @return char* 堆分配的 JWT 字符串，调用方需 free()
 */
char*
jwt_generate_token_with_ttl(csilk_ctx_t* c, int64_t user_id, int token_version, int expire_sec);

/**
 * @brief 生成 2FA 临时受限 JWT 令牌 (type: "2fa_pending")
 *
 * 仅用于 2FA 验证登录接口 (/api/auth/2fa/verify-login)，有效期短 (默认300秒)，
 * jwt_middleware 将对所有业务路由拦截拒绝该类型令牌。
 *
 * @param[in,out] c csilk HTTP 上下文指针，可为 NULL
 * @param[in] user_id 目标用户主键 ID
 * @param[in] token_version 当前用户的 Token 版本号
 * @param[in] expire_sec 有效期秒数（<=0 默认为 300）
 *
 * @return char* 堆分配的 JWT 字符串，调用方需 free()
 */
char* jwt_generate_temp_token(csilk_ctx_t* c, int64_t user_id, int token_version, int expire_sec);

/**
 * @brief 生成 IM 机器人绑定码 JWT (type: "im_bind")
 *
 * 仅用于 IM 网关 (QQ / 微信个人号) 回调 /api/im/:platform/{bind,chat}。
 * 有效期短 (默认300秒)，jwt_middleware 仅放行该类型令牌访问 /api/im/ 路径，
 * 无法访问其他业务端点。
 *
 * @param[in,out] c csilk HTTP 上下文指针，可为 NULL
 * @param user_id 目标用户 ID
 * @param token_version 用户 Token 版本号
 * @param expire_sec 有效期秒数（<=0 默认为 300）
 *
 * @return char* 堆分配的 JWT 字符串，调用方需 free()
 */
char*
jwt_generate_im_bind_token(csilk_ctx_t* c, int64_t user_id, int token_version, int expire_sec);

/**
 * @brief 生成绑定到指定 (platform, im_user_id) 的 IM 对话长效 JWT (type: "im_chat")
 *
 * 仅放行 /api/im/<platform>/chat 与 /api/im/tasks/<id>，禁止访问 /bind 与管理接口。
 */
char* jwt_generate_im_chat_token(csilk_ctx_t* c,
                                 int64_t      user_id,
                                 int          token_version,
                                 const char*  platform,
                                 const char*  im_user_id,
                                 int          expire_sec);

/**
 * @brief 从请求上下文中提取已由 jwt_middleware 校验并挂载的用户 ID
 *
 * 从上下文属性 "jwt_payload" 中安全读取 "sub" 声明，且不会销毁或消耗该载荷指针。
 *
 * @param[in,out] c csilk HTTP 上下文指针，不可为 NULL
 *
 * @return int64_t 提取的用户 ID
 * @retval >0 用户主键 ID
 * @retval -1 上下文中无 jwt_payload 载荷或用户未通过鉴权
 *
 * @note 线程安全性：线程安全，仅读取当前请求上下文。
 */
int64_t jwt_get_user_id(csilk_ctx_t* c);

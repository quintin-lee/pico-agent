#pragma once

/**
 * @file ctx.h
 * @brief 请求上下文辅助工具与权限校验接口
 *
 * 提供基于 HTTP 请求上下文快速提取已认证用户 ID 与 SQL 参数构建的内联工具函数。
 */

#include "csilk/csilk.h"
#include "common/jwt.h"
#include "common/request_body.h"
#include "common/response.h"
#include "common/db.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * @brief 从请求上下文中提取已认证的用户 ID
 *
 * 从 HTTP 请求上下文中检索经过 JWT 中间件校验的用户 ID。
 * 若提取失败（未登录或 Token 无效），将自动向客户端发送 401 Unauthorized 响应。
 *
 * @param[in,out] c csilk HTTP 上下文指针，不可为 NULL
 *
 * @return int64_t 用户 ID
 * @retval >0 成功提取的用户主键 ID
 * @retval -1 提取失败（未通过认证），已发送 401 响应
 *
 * @note 线程安全性：线程安全，仅读取当前请求上下文。
 */
static inline int64_t
ctx_user_id(csilk_ctx_t* c)
{
    int64_t uid = jwt_get_user_id(c);
    if (uid <= 0) {
        respond_unauthorized(c);
        return -1;
    }
    return uid;
}

/**
 * @brief 将 int64_t 用户 ID 格式化为固定长度字符串
 *
 * 用于方便地构建 SQL 参数化查询数组。
 *
 * @param[in] user_id 目标用户 ID
 * @param[out] out 接收格式化字符串的字符数组（缓冲区长度至少为 32 字节）
 *
 * @note 内存所有权：由调用方提供缓冲区。
 */
static inline void
ctx_uid_str(int64_t user_id, char out[static 32])
{
    snprintf(out, 32, "%lld", (long long)user_id);
}

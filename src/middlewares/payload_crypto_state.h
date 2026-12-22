#pragma once

/**
 * @file payload_crypto_state.h
 * @brief payload_crypto_middleware 内部状态与基础密码学辅助接口
 *
 * 拆分 AES-256-GCM 加解密原语、Nonce 防重放缓存与解密失败 IP 惩罚桶，
 * 以保持主中间件源码精简且满足单文件行数限制。
 */

#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 校验并记录请求 Nonce（256x32 组相联防重放缓存，TTL 120s）
 *
 * @param[in] kid   公钥指纹
 * @param[in] nonce 客户端随机 Nonce
 * @return true 首次见到并已插入；false 参数过长或发生重放
 */
bool mf_nonce_check_and_insert(const char* kid, const char* nonce);

/**
 * @brief 解析当前请求的客户端 IP（未开启 TRUST_PROXY 时忽略伪造代理头）
 *
 * @param[in]  c       csilk 请求上下文
 * @param[out] out     IP 字符串输出缓冲区
 * @param[in]  out_cap 缓冲区容量
 */
void mf_effective_client_ip(csilk_ctx_t* c, char* out, size_t out_cap);

/**
 * @brief 判断指定客户端 IP 是否处于解密失败惩罚冷却状态（60s 内失败 >= 10 次）
 *
 * @param[in] ip 客户端 IP 字符串
 * @return true 已被限流惩罚；false 正常放行
 */
bool mf_ip_is_penalized(const char* ip);

/**
 * @brief 为指定客户端 IP 记录一次解密失败（触发 60s 滑动窗口计数）
 *
 * @param[in] ip 客户端 IP 字符串
 */
void mf_ip_record_decrypt_failure(const char* ip);

#ifdef __cplusplus
}
#endif

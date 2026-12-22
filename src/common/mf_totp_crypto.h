#pragma once

/**
 * @file common/mf_totp_crypto.h
 * @brief 基于 Secret Manager 派生密钥的 TOTP Secret AEAD (AES-256-GCM) 加密存储辅助接口
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 判断存储的 totp_secret 字段是否为 AEAD 密文格式
 */
bool mf_totp_secret_is_encrypted(const char* stored);

/**
 * @brief 使用从 Secret Manager 派生的密钥及用户 AAD 加密明文 Base32 TOTP secret
 *
 * 输出格式: "enc:v1:<base64url(12B IV || ciphertext || 16B GCM tag)>"
 *
 * @param[in]  user_id      关联用户 ID（绑定为 GCM AAD，防跨用户密文替换）
 * @param[in]  plain_base32 明文 Base32 密钥
 * @param[out] out_enc      输出密文缓冲区
 * @param[in]  out_cap      输出缓冲区容量
 * @return 0 成功；-1 参数错误、主密钥未配置或加密失败
 */
int mf_totp_secret_encrypt(int64_t user_id, const char* plain_base32, char* out_enc, size_t out_cap);

/**
 * @brief 解密数据库存储的 TOTP secret（兼容历史未加密 Base32 存量记录）
 *
 * @param[in]  user_id   关联用户 ID
 * @param[in]  stored    数据库中存储的字符串
 * @param[out] out_plain 明文 Base32 输出缓冲区
 * @param[in]  out_cap   输出缓冲区容量
 * @return 0 成功；-1 格式非法、主密钥缺失、篡改或 AAD 校验失败
 */
int mf_totp_secret_decrypt(int64_t user_id, const char* stored, char* out_plain, size_t out_cap);

#ifdef __cplusplus
}
#endif

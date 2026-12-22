#pragma once

/**
 * @file payload_crypto_middleware.h
 * @brief 全接口混合加密中间件（RSA-OAEP-SHA256 + AES-256-GCM）
 *
 * 在不修改 deps/csilk 的前提下，通过 Header 携带密钥信封（X-Enc-*）、
 * 上下文挂载解密载荷（common/request_body.h）与 csilk_ctx_set_response_body_ex()
 * 实现请求体、敏感 Query 与响应体的透明加解密、防重放及抗 RSA CPU DoS 限流。
 */

#include "csilk/csilk.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief HTTP 全接口加解密中间件入口
 */
void payload_crypto_middleware(csilk_ctx_t* c);

/**
 * @brief 重置进程内 Nonce 防重放缓存与解密失败 IP 惩罚桶（仅供单元测试使用）
 */
void payload_crypto_reset_state(void);

/**
 * @brief AES-256-GCM 认证加密（输出格式为 ciphertext || 16-byte tag）
 *
 * @param[in]  key            32 字节 AES-256 密钥
 * @param[in]  iv             12 字节随机 IV
 * @param[in]  aad            关联认证数据（可为 NULL）
 * @param[in]  aad_len        AAD 字节长度
 * @param[in]  pt             明文输入（pt_len==0 时可为 NULL）
 * @param[in]  pt_len         明文长度
 * @param[out] out_ct_and_tag 输出缓冲区（容量至少 pt_len + 16 字节）
 * @param[out] out_len        实际输出字节数（pt_len + 16）
 * @return int 0 成功，-1 失败
 */
int mf_aes_gcm_encrypt(const uint8_t  key[32],
                       const uint8_t  iv[12],
                       const uint8_t* aad,
                       size_t         aad_len,
                       const uint8_t* pt,
                       size_t         pt_len,
                       uint8_t*       out_ct_and_tag,
                       size_t*        out_len);

/**
 * @brief AES-256-GCM 认证解密（输入格式为 ciphertext || 16-byte tag）
 *
 * @param[in]  key            32 字节 AES-256 密钥
 * @param[in]  iv             12 字节 IV
 * @param[in]  aad            关联认证数据（可为 NULL）
 * @param[in]  aad_len        AAD 字节长度
 * @param[in]  ct_and_tag     密文与 16 字节认证 Tag 拼接缓冲
 * @param[in]  ct_and_tag_len 输入总长度（必须 >= 16）
 * @param[out] out_pt         明文输出缓冲区（容量至少 ct_and_tag_len - 16；调用方自行按需预留 +1 NUL）
 * @param[out] out_len        实际明文字节数
 * @return int 0 成功，-1 参数无效或认证 Tag 校验失败
 */
int mf_aes_gcm_decrypt(const uint8_t  key[32],
                       const uint8_t  iv[12],
                       const uint8_t* aad,
                       size_t         aad_len,
                       const uint8_t* ct_and_tag,
                       size_t         ct_and_tag_len,
                       uint8_t*       out_pt,
                       size_t*        out_len);

#ifdef __cplusplus
}
#endif

#pragma once

/**
 * @file key_manager.h
 * @brief RSA 密钥对生命周期管理、双槽平滑轮换与非对称加解密接口
 *
 * 管理服务端进程内生命周期的 RSA-2048 密钥对（active + previous 宽限槽），
 * 提供公钥获取（PEM / JWK / kid / enc_mode）、密钥轮换、DEK 解包与登录密码解密等接口。
 */

#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUTH_KEY_KID_HEX_LEN 16
#define AUTH_KEY_ERR_DECRYPT (-1)
#define AUTH_KEY_ERR_EXPIRED_KID (-2)

typedef enum {
    MF_ENC_MODE_OFF = 0,
    MF_ENC_MODE_OPTIONAL = 1,
    MF_ENC_MODE_REQUIRED = 2,
} mf_enc_mode_t;

/**
 * @brief 初始化服务端 RSA-2048 密钥对（支持 PICO_AGENT_RSA_KEY_PATH 持久化加载）
 * @return int 0 成功，-1 失败
 */
int auth_key_init(void);

/**
 * @brief 轮换 RSA-2048 密钥对，旧密钥保留在 previous 宽限槽中
 * @param[in] grace_sec 旧密钥宽限有效秒数（<=0 默认 300 秒）
 * @return int 0 成功，-1 失败
 */
int auth_key_rotate(int grace_sec);

/**
 * @brief 读取当前全接口加密策略模式（PICO_AGENT_API_ENCRYPTION=off|optional|required）
 */
mf_enc_mode_t auth_key_get_enc_mode(void);

/**
 * @brief 获取当前全接口加密策略模式字符串（"off" / "optional" / "required"）
 */
const char* auth_key_get_enc_mode_str(void);

/**
 * @brief 获取当前激活公钥指纹（16 位小写十六进制 SHA-256 前 8 字节）
 * @param[out] out_kid 输出缓冲区（至少 17 字节）
 * @return int 0 成功，-1 未初始化或参数无效
 */
int auth_key_get_kid(char out_kid[17]);

/**
 * @brief 检查给定 kid 是否匹配当前激活槽或未过期的 previous 宽限槽
 */
bool auth_key_has_valid_kid(const char* kid);

/**
 * @brief 获取 PEM 编码的当前激活 RSA 公钥字符串（只读）
 */
const char* auth_key_get_public_pem(void);

/**
 * @brief 获取 PEM 编码的当前激活 RSA 私钥字符串（只读，严禁对外暴露）
 */
const char* auth_key_get_private_pem(void);

/**
 * @brief 使用指定 kid 对应的私钥解密 RSA-OAEP-SHA256 Base64URL 密文为原始字节（不追加 NUL）
 *
 * @param[in]  kid               公钥指纹
 * @param[in]  ciphertext_b64url Base64URL 编码密文
 * @param[out] out_buf           原始明文字节输出缓冲区（如 32 字节 AES-256 DEK）
 * @param[in,out] out_len        输入容量，输出实际解密字节数
 * @return int 0 成功，AUTH_KEY_ERR_EXPIRED_KID 表示 kid 未知或过期，AUTH_KEY_ERR_DECRYPT 表示解密失败
 */
int auth_key_decrypt_for_kid(const char* kid,
                             const char* ciphertext_b64url,
                             uint8_t*    out_buf,
                             size_t*     out_len);

/**
 * @brief 使用服务端私钥解密 RSA-OAEP Base64URL 编码的密码密文（自动追加 '\0'，兼容 active/previous）
 */
int auth_key_decrypt(const char* ciphertext_b64url, char* out_buf, size_t* out_len);

/**
 * @brief HTTP 控制器处理函数：GET /api/auth/public-key
 * 返回 JWK 公钥、kid、enc_version、enc_mode、alg 与 server_time。
 */
void auth_public_key(csilk_ctx_t* c);

#ifdef __cplusplus
}
#endif

#pragma once

/**
 * @file request_body.h
 * @brief 零 csilk 侵入的加密请求体上下文与适配层
 *
 * payload_crypto_middleware 解密请求体后将明文缓冲挂载到 csilk 上下文（MF_ENC_CTX_KEY），
 * 业务控制器统一通过 mf_bind_json / mf_get_body / mf_multipart_parse 读取请求体：
 * 当存在已解密载荷时直接消费解密结果，否则透传至 csilk 原生接口。
 */

#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MF_ENC_CTX_KEY "mf_enc_ctx"
#define MF_ENC_DEK_LEN 32

typedef struct {
    uint8_t  dek[MF_ENC_DEK_LEN];
    char     method[16];
    char     path[256];
    char     ts_str[32];
    char     nonce[64];
    char     kid[32];
    char*    req_plain_body;
    size_t   req_plain_len;
    char     orig_content_type[256];
    bool     is_binary_req;
    uint64_t sse_seq;
    bool     sse_active;
} mf_enc_ctx_t;

/**
 * @brief 释放并安全擦除加密请求上下文（OPENSSL_cleanse 清除 DEK 与明文缓冲）
 */
void mf_enc_ctx_free(void* raw);

/**
 * @brief 获取当前请求绑定的加密上下文（未启用加密的请求返回 NULL）
 */
mf_enc_ctx_t* mf_enc_ctx_get(csilk_ctx_t* c);

/**
 * @brief 绑定 JSON 请求体（优先解析中间件解密后的明文 JSON，否则回退 csilk_bind_json）
 */
csilk_json_t* mf_bind_json(csilk_ctx_t* c);

/**
 * @brief 获取原始请求体指针与字节长度（优先返回解密后的明文缓冲，否则回退 csilk_ctx_get_body）
 */
const char* mf_get_body(csilk_ctx_t* c, size_t* out_len);

/**
 * @brief 解析 multipart/form-data 请求体（优先按 X-Enc-Orig-Type 的 boundary 解析解密缓冲）
 * @return int 0 成功，-1 解析异常或参数无效
 */
int mf_multipart_parse(csilk_ctx_t* c, csilk_multipart_handler_t handler);

#ifdef __cplusplus
}
#endif

#pragma once

/**
 * @file request_body.h
 * @brief Zero-intrusion encrypted request body context and adapter layer for csilk
 *
 * After payload_crypto_middleware decrypts the request body, it attaches the plaintext buffer to the csilk
 * context (MF_ENC_CTX_KEY); business controllers uniformly read the body via mf_bind_json / mf_get_body /
 * mf_multipart_parse: when a decrypted payload exists it is consumed directly, otherwise it passes through
 * to the native csilk interfaces.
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
 * @brief Free and securely wipe the encrypted request context (OPENSSL_cleanse clears DEK and plaintext buffer)
 */
void mf_enc_ctx_free(void* raw);

/**
 * @brief Get the encrypted context bound to the current request (NULL for requests without encryption)
 */
mf_enc_ctx_t* mf_enc_ctx_get(csilk_ctx_t* c);

/**
 * @brief Bind a JSON request body (prefer parsing middleware-decrypted plaintext JSON, else fall back to csilk_bind_json)
 */
csilk_json_t* mf_bind_json(csilk_ctx_t* c);

/**
 * @brief Get the raw request body pointer and byte length (prefer decrypted plaintext buffer, else fall back to csilk_ctx_get_body)
 */
const char* mf_get_body(csilk_ctx_t* c, size_t* out_len);

/**
 * @brief Parse a multipart/form-data body (prefer parsing the decrypted buffer using the X-Enc-Orig-Type boundary)
 * @return int 0 on success, -1 on parse error or invalid parameters
 */
int mf_multipart_parse(csilk_ctx_t* c, csilk_multipart_handler_t handler);

#ifdef __cplusplus
}
#endif

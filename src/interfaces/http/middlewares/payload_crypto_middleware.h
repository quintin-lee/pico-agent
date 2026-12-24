#pragma once

/**
 * @file payload_crypto_middleware.h
 * @brief Global API hybrid encryption middleware (RSA-OAEP-SHA256 + AES-256-GCM)
 *
 * Without modifying deps/csilk, implements transparent encryption/decryption of request bodies, sensitive query
 * strings and response bodies, replay protection and anti-RSA-CPU-DoS rate limiting via Header-carried key envelopes
 * (X-Enc-*), context-attached decrypted payloads (common/request_body.h) and csilk_ctx_set_response_body_ex().
 */

#include "csilk/csilk.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Global API encrypt/decrypt middleware entry
 */
void payload_crypto_middleware(csilk_ctx_t* c);

/**
 * @brief Reset the process-local Nonce replay cache and decryption-failure IP penalty buckets (for unit tests only)
 */
void payload_crypto_reset_state(void);

/**
 * @brief AES-256-GCM authenticated encryption (output format ciphertext || 16-byte tag)
 *
 * @param[in]  key            32-byte AES-256 key
 * @param[in]  iv             12-byte random IV
 * @param[in]  aad            associated authentication data (may be NULL)
 * @param[in]  aad_len        AAD length in bytes
 * @param[in]  pt             plaintext input (may be NULL when pt_len==0)
 * @param[in]  pt_len         plaintext length
 * @param[out] out_ct_and_tag output buffer (capacity at least pt_len + 16 bytes)
 * @param[out] out_len        actual output byte count (pt_len + 16)
 * @return int 0 on success, -1 on failure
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
 * @brief AES-256-GCM authenticated decryption (input format ciphertext || 16-byte tag)
 *
 * @param[in]  key            32-byte AES-256 key
 * @param[in]  iv             12-byte IV
 * @param[in]  aad            associated authentication data (may be NULL)
 * @param[in]  aad_len        AAD length in bytes
 * @param[in]  ct_and_tag     buffer concatenating ciphertext and the 16-byte authentication tag
 * @param[in]  ct_and_tag_len total input length (must be >= 16)
 * @param[out] out_pt         plaintext output buffer (capacity at least ct_and_tag_len - 16; caller reserves +1 for NUL as needed)
 * @param[out] out_len        actual plaintext byte count
 * @return int 0 on success, -1 invalid parameters or authentication tag check failure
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

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief AES-256-GCM authenticated encryption (output format ciphertext || 16-byte tag)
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

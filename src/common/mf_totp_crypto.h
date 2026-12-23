#pragma once

/**
 * @file common/mf_totp_crypto.h
 * @brief Helper interface for AEAD (AES-256-GCM) encrypted storage of TOTP secrets using keys derived from Secret Manager
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Check whether a stored totp_secret field is in AEAD ciphertext format
 */
bool mf_totp_secret_is_encrypted(const char* stored);

/**
 * @brief Encrypt a plaintext Base32 TOTP secret with a key derived from Secret Manager and user AAD
 *
 * Output format: "enc:v1:<base64url(12B IV || ciphertext || 16B GCM tag)>"
 *
 * @param[in]  user_id      associated user ID (bound as GCM AAD to prevent cross-user ciphertext substitution)
 * @param[in]  plain_base32 plaintext Base32 secret
 * @param[out] out_enc      output ciphertext buffer
 * @param[in]  out_cap      output buffer capacity
 * @return 0 on success; -1 on invalid parameters, missing master key or encryption failure
 */
int mf_totp_secret_encrypt(int64_t user_id, const char* plain_base32, char* out_enc, size_t out_cap);

/**
 * @brief Decrypt a TOTP secret stored in the database (compatible with legacy unencrypted Base32 records)
 *
 * @param[in]  user_id   associated user ID
 * @param[in]  stored    string stored in the database
 * @param[out] out_plain plaintext Base32 output buffer
 * @param[in]  out_cap   output buffer capacity
 * @return 0 on success; -1 on invalid format, missing master key, tampering or AAD check failure
 */
int mf_totp_secret_decrypt(int64_t user_id, const char* stored, char* out_plain, size_t out_cap);

#ifdef __cplusplus
}
#endif

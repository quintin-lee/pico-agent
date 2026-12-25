#pragma once

/**
 * @file key_manager.h
 * @brief RSA key pair lifecycle management, dual-slot smooth rotation and asymmetric encrypt/decrypt interface
 *
 * Manages process-lifetime RSA-2048 key pairs (active + previous grace slot),
 * providing public key retrieval (PEM / JWK / kid / enc_mode), key rotation, DEK unwrapping and login password decryption.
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
 * @brief Initialize the server RSA-2048 key pair (supports persistent loading via PICO_AGENT_RSA_KEY_PATH)
 * @return int 0 on success, -1 on failure
 */
int auth_key_init(void);

/**
 * @brief Rotate the RSA-2048 key pair, keeping the old key in the previous grace slot
 * @param[in] grace_sec grace validity seconds for the old key (<=0 defaults to 300 seconds)
 * @return int 0 on success, -1 on failure
 */
int auth_key_rotate(int grace_sec);

/**
 * @brief Read the current global API encryption policy mode (PICO_AGENT_API_ENCRYPTION=off|optional|required)
 */
mf_enc_mode_t auth_key_get_enc_mode(void);

/**
 * @brief Get the current global API encryption policy mode string ("off" / "optional" / "required")
 */
const char* auth_key_get_enc_mode_str(void);

/**
 * @brief Get the currently active public key fingerprint (16 lowercase hex chars of the first 8 bytes of SHA-256)
 * @param[out] out_kid output buffer (at least 17 bytes)
 * @return int 0 on success, -1 uninitialized or invalid parameters
 */
int auth_key_get_kid(char out_kid[17]);

/**
 * @brief Check whether a given kid matches the active slot or an unexpired previous grace slot
 */
bool auth_key_has_valid_kid(const char* kid);

/**
 * @brief Get the PEM-encoded active RSA public key string (read-only)
 */
const char* auth_key_get_public_pem(void);

/**
 * @brief Get the PEM-encoded active RSA private key string (read-only, never expose externally)
 */
const char* auth_key_get_private_pem(void);

/**
 * @brief Thread-safe copy of the active RSA private key PEM into caller buffer.
 * @return 0 on success, -1 if uninitialized or buffer too small
 */
int auth_key_copy_private_pem(char* out_buf, size_t out_cap);

/**
 * @brief Decrypt RSA-OAEP-SHA256 Base64URL ciphertext with the private key for a given kid into raw bytes (no NUL appended)
 *
 * @param[in]  kid               public key fingerprint
 * @param[in]  ciphertext_b64url Base64URL-encoded ciphertext
 * @param[out] out_buf           output buffer for raw plaintext bytes (e.g. 32-byte AES-256 DEK)
 * @param[in,out] out_len        input capacity, output actual decrypted byte count
 * @return int 0 on success, AUTH_KEY_ERR_EXPIRED_KID for unknown/expired kid, AUTH_KEY_ERR_DECRYPT for decryption failure
 */
int auth_key_decrypt_for_kid(const char* kid,
                             const char* ciphertext_b64url,
                             uint8_t*    out_buf,
                             size_t*     out_len);

/**
 * @brief Decrypt RSA-OAEP Base64URL-encoded password ciphertext with the server private key (appends '\0', compatible with active/previous)
 */
int auth_key_decrypt(const char* ciphertext_b64url, char* out_buf, size_t* out_len);

/**
 * @brief HTTP controller handler: GET /api/auth/public-key
 * Returns the JWK public key, kid, enc_version, enc_mode, alg and server_time.
 */
void auth_public_key(csilk_ctx_t* c);

#ifdef __cplusplus
}
#endif

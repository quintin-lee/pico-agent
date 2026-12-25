#pragma once

/**
 * @file payload_crypto_middleware.h
 * @brief Global API hybrid encryption middleware (RSA-OAEP-SHA256 + AES-256-GCM)
 *
 * Without modifying deps/csilk, implements transparent encryption/decryption of request bodies, sensitive query
 * strings and response bodies, replay protection and anti-RSA-CPU-DoS rate limiting via Header-carried key envelopes
 * (X-Enc-*), context-attached decrypted payloads (common/request_body.h) and csilk_ctx_set_response_body_ex().
 */

#include "common/crypto/aes_gcm.h"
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

#ifdef __cplusplus
}
#endif

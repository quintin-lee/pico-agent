#pragma once

/**
 * @file payload_crypto_state.h
 * @brief Internal state and basic crypto helper interfaces for payload_crypto_middleware
 *
 * Splits out AES-256-GCM encrypt/decrypt primitives, the Nonce replay cache and decryption-failure IP penalty
 * buckets to keep the main middleware source concise and within single-file line limits.
 */

#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Validate and record a request Nonce (256x32 set-associative replay cache, TTL 120s)
 *
 * @param[in] kid   public key fingerprint
 * @param[in] nonce client random Nonce
 * @return true first seen and inserted; false parameter too long or replay detected
 */
bool mf_nonce_exists(const char* kid, const char* nonce);
int  mf_nonce_check_and_insert_ex(const char* kid, const char* nonce);
bool mf_nonce_check_and_insert(const char* kid, const char* nonce);

/**
 * @brief Resolve the client IP of the current request (ignores forged proxy headers when TRUST_PROXY is off)
 *
 * @param[in]  c       csilk request context
 * @param[out] out     IP string output buffer
 * @param[in]  out_cap buffer capacity
 */
void mf_effective_client_ip(csilk_ctx_t* c, char* out, size_t out_cap);

/**
 * @brief Check whether a client IP is in decryption-failure penalty cooldown (>= 10 failures within 60s)
 *
 * @param[in] ip client IP string
 * @return true rate-limit penalized; false normal pass
 */
bool mf_ip_is_penalized(const char* ip);

/**
 * @brief Record one decryption failure for a client IP (triggers a 60s sliding-window counter)
 *
 * @param[in] ip client IP string
 */
void mf_ip_record_decrypt_failure(const char* ip);

#ifdef __cplusplus
}
#endif

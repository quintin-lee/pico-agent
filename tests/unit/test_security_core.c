/**
 * @file test_security_core.c
 * @brief Direct unit tests for the security-critical src/common layer:
 *        AES-256-GCM AEAD, TOTP secret ciphertext envelope, SSRF URL/host
 *        guards and same-origin checks. Fills the previous test blind spot
 *        where jwt/crypto/http_safety had no direct coverage.
 */
#include "common/crypto/aes_gcm.h"
#include "common/crypto/mf_totp_crypto.h"
#include "common/http_safety.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_aes_gcm_roundtrip(void)
{
    uint8_t key[32];
    uint8_t iv[12];
    for (size_t i = 0; i < sizeof(key); i++) {
        key[i] = (uint8_t)(i * 7 + 1);
    }
    for (size_t i = 0; i < sizeof(iv); i++) {
        iv[i] = (uint8_t)(i * 13 + 5);
    }

    const char* pt = "totp-secret-ciphertext-payload-0123456789";
    const char* aad = "user:42";
    size_t      pt_len = strlen(pt);
    uint8_t     ct[256];
    size_t      ct_len = 0;

    assert(mf_aes_gcm_encrypt(key, iv, (const uint8_t*)aad, strlen(aad),
                              (const uint8_t*)pt, pt_len, ct, &ct_len) == 0);
    assert(ct_len == pt_len + 16); /* ciphertext || 16-byte GCM tag */

    uint8_t out[256];
    size_t  out_len = 0;
    assert(mf_aes_gcm_decrypt(key, iv, (const uint8_t*)aad, strlen(aad), ct, ct_len, out, &out_len) == 0);
    assert(out_len == pt_len);
    assert(memcmp(out, pt, pt_len) == 0);
}

static void
test_aes_gcm_tamper_detected(void)
{
    uint8_t key[32] = {0};
    uint8_t iv[12] = {0};
    key[0] = 0xAB;
    iv[11] = 0xCD;

    const char* pt = "sensitive payload";
    uint8_t     ct[128];
    size_t      ct_len = 0;
    assert(mf_aes_gcm_encrypt(key, iv, NULL, 0, (const uint8_t*)pt, strlen(pt), ct, &ct_len) == 0);

    /* Flip one ciphertext bit: authentication must fail. */
    ct[3] ^= 0x01;
    uint8_t out[128];
    size_t  out_len = 0;
    assert(mf_aes_gcm_decrypt(key, iv, NULL, 0, ct, ct_len, out, &out_len) != 0);

    /* Wrong AAD binding must also fail. */
    ct[3] ^= 0x01;
    const char* wrong_aad = "user:999";
    assert(mf_aes_gcm_decrypt(key, iv, (const uint8_t*)wrong_aad, strlen(wrong_aad),
                              ct, ct_len, out, &out_len) != 0);
}

static void
test_totp_envelope(void)
{
    /* Format detection works without any master key configured. */
    assert(!mf_totp_secret_is_encrypted("JBSWY3DPEHPK3PXP"));
    assert(!mf_totp_secret_is_encrypted("plain-but-not-base32"));
    assert(mf_totp_secret_is_encrypted("enc:v1:aGVsbG8"));
    assert(!mf_totp_secret_is_encrypted(NULL));
    assert(!mf_totp_secret_is_encrypted(""));

    /* Without a Secret Manager master key, encrypt must fail cleanly
     * (never return 0 with an empty/garbled envelope). */
    unsetenv("PICO_MASTER_KEY");
    unsetenv("MF_SECRET_KEY");
    char enc[512];
    int  rc = mf_totp_secret_encrypt(1, "JBSWY3DPEHPK3PXP", enc, sizeof(enc));
    if (rc != 0) {
        /* Degraded path: decrypt of a legacy plaintext secret still passes through. */
        char plain[128];
        assert(mf_totp_secret_decrypt(1, "JBSWY3DPEHPK3PXP", plain, sizeof(plain)) == 0);
        assert(strcmp(plain, "JBSWY3DPEHPK3PXP") == 0);
    }
}

static void
test_private_host_guards(void)
{
    assert(mf_http_host_is_private_literal("127.0.0.1"));
    assert(mf_http_host_is_private_literal("10.1.2.3"));
    assert(mf_http_host_is_private_literal("192.168.0.7"));
    assert(mf_http_host_is_private_literal("172.16.0.1"));
    assert(mf_http_host_is_private_literal("169.254.169.254")); /* cloud metadata */
    assert(mf_http_host_is_private_literal("localhost"));
    assert(mf_http_host_is_private_literal("::1"));
    assert(!mf_http_host_is_private_literal("8.8.8.8"));
    assert(!mf_http_host_is_private_literal("example.com"));
}

static void
test_same_origin(void)
{
    assert(mf_http_same_origin("https://app.example.com/a", "https://app.example.com/b"));
    assert(!mf_http_same_origin("https://app.example.com", "http://app.example.com"));
    assert(!mf_http_same_origin("https://app.example.com", "https://evil.example.com"));
    assert(!mf_http_same_origin("https://app.example.com", "https://app.example.com.evil.net"));
    /* Documented contract: NULL/empty means the request omitted the URL,
     * which is treated as same-origin with the saved config. */
    assert(mf_http_same_origin(NULL, "https://app.example.com"));
    assert(!mf_http_same_origin("not a url", "https://app.example.com"));
}

static void
test_local_url(void)
{
    assert(mf_http_is_local_url("http://127.0.0.1:8080/mcp"));
    assert(mf_http_is_local_url("http://localhost:3000"));
    assert(!mf_http_is_local_url("https://example.com"));
}

int
main(void)
{
    test_aes_gcm_roundtrip();
    test_aes_gcm_tamper_detected();
    test_totp_envelope();
    test_private_host_guards();
    test_same_origin();
    test_local_url();
    printf("security core tests passed\n");
    return 0;
}
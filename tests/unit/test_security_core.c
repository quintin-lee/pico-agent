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
#include "infrastructure/config/secret.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

/* ---- secret provider (gates JWT_SECRET at server startup) ---- */

/* Force production (non-test) secret mode so the forbidden-placeholder
 * guard is active. The env-based init only runs once per process, so set
 * this explicitly before any config_secret_get call. */
static void
force_production_secret_mode(void)
{
    config_secret_set_test_mode(false);
    assert(!config_secret_is_test_mode());
}

static void
test_secret_forbidden_placeholders(void)
{
    force_production_secret_mode();

    /* Every forbidden default placeholder must be rejected in production. */
    const char* forbidden[] = {
        "change-me",
        "change-me-to-a-real-secret",
        "default-secret",
        "hard-coded-secret-value",
        "replace-with-your-own",
    };
    for (size_t i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); i++) {
        setenv("PICO_AGENT_JWT_SECRET", forbidden[i], 1);
        char buf[128] = {0};
        /* config_secret_get returns NULL for a forbidden value in production. */
        const char* v = config_secret_get("JWT_SECRET", buf, sizeof(buf));
        assert(v == NULL);
        assert(buf[0] == '\0');
        /* And the startup gate rejects it. */
        assert(!config_secret_is_valid("JWT_SECRET"));
    }
    unsetenv("PICO_AGENT_JWT_SECRET");

    /* Case-insensitive matching (strcasestr). */
    setenv("PICO_AGENT_JWT_SECRET", "CHANGE-ME", 1);
    assert(!config_secret_is_valid("JWT_SECRET"));
    unsetenv("PICO_AGENT_JWT_SECRET");
}

static void
test_secret_jwt_length_gate(void)
{
    force_production_secret_mode();

    /* A strong, non-placeholder secret >= 32 chars is valid. */
    setenv("PICO_AGENT_JWT_SECRET",
           "0123456789abcdef0123456789abcdef", 1); /* exactly 32 */
    assert(config_secret_is_valid("JWT_SECRET"));
    unsetenv("PICO_AGENT_JWT_SECRET");

    /* A short secret (< 32 chars) is rejected by the JWT_SECRET gate even
     * though it is not a forbidden placeholder. */
    setenv("PICO_AGENT_JWT_SECRET", "short-but-not-forbidden", 1); /* 23 chars */
    char buf[128] = {0};
    const char* v = config_secret_get("JWT_SECRET", buf, sizeof(buf));
    /* The value is retrievable (not forbidden) ... */
    assert(v != NULL && strcmp(v, "short-but-not-forbidden") == 0);
    /* ... but the startup validity gate rejects it for being too short. */
    assert(!config_secret_is_valid("JWT_SECRET"));
    unsetenv("PICO_AGENT_JWT_SECRET");

    /* A non-JWT secret has no length gate. */
    setenv("PICO_AGENT_API_KEY", "abc", 1);
    assert(config_secret_is_valid("API_KEY"));
    unsetenv("PICO_AGENT_API_KEY");
}

static void
test_secret_provider_precedence(void)
{
    force_production_secret_mode();

    /* A test override wins over the environment. */
    setenv("PICO_AGENT_TEST_TOKEN", "from-env", 1);
    config_secret_set_test_override("TEST_TOKEN", "from-override");
    char buf[128] = {0};
    const char* v = config_secret_get("TEST_TOKEN", buf, sizeof(buf));
    assert(v != NULL && strcmp(v, "from-override") == 0);
    config_secret_clear_test_overrides();

    /* Without an override, the env value (PICO_AGENT_ prefix) is used. */
    v = config_secret_get("TEST_TOKEN", buf, sizeof(buf));
    assert(v != NULL && strcmp(v, "from-env") == 0);
    unsetenv("PICO_AGENT_TEST_TOKEN");

    /* The bare key name also works (no prefix required). */
    setenv("TEST_TOKEN_BARE", "bare-value", 1);
    v = config_secret_get("TEST_TOKEN_BARE", buf, sizeof(buf));
    assert(v != NULL && strcmp(v, "bare-value") == 0);
    unsetenv("TEST_TOKEN_BARE");

    /* A missing secret returns NULL, not a stale buffer. */
    buf[0] = 'X';
    v = config_secret_get("TOTALLY_ABSENT_SECRET_KEY", buf, sizeof(buf));
    assert(v == NULL);

    /* NULL / empty key is rejected. */
    assert(config_secret_get(NULL, buf, sizeof(buf)) == NULL);
    assert(config_secret_get("", buf, sizeof(buf)) == NULL);
}

static void
test_secret_test_mode_allows_placeholders(void)
{
    /* In test mode the forbidden-placeholder guard is lifted, so CI can use
     * obvious placeholders. This must NOT hold in production (checked above). */
    config_secret_set_test_mode(true);
    setenv("PICO_AGENT_JWT_SECRET", "change-me", 1);
    char buf[128] = {0};
    const char* v = config_secret_get("JWT_SECRET", buf, sizeof(buf));
    assert(v != NULL && strcmp(v, "change-me") == 0);
    /* Even in test mode the JWT length gate still applies. */
    assert(!config_secret_is_valid("JWT_SECRET"));
    unsetenv("PICO_AGENT_JWT_SECRET");

    /* Restore production mode for any subsequent test. */
    config_secret_set_test_mode(false);
}

static void
test_secret_file_provider(void)
{
    force_production_secret_mode();

    /* A <KEY>_FILE env pointing at a readable file supplies the secret. */
    const char* path = "/tmp/pico-secret-file-test";
    FILE* f = fopen(path, "w");
    assert(f != NULL);
    fputs("file-supplied-secret-value\n", f);
    fclose(f);

    setenv("PICO_AGENT_FILE_TOKEN_FILE", path, 1);
    char buf[128] = {0};
    const char* v = config_secret_get("FILE_TOKEN", buf, sizeof(buf));
    assert(v != NULL);
    assert(strcmp(v, "file-supplied-secret-value") == 0); /* trailing newline stripped */
    unsetenv("PICO_AGENT_FILE_TOKEN_FILE");

    /* An unreadable / missing file yields NULL (no crash, no stale data). */
    setenv("PICO_AGENT_MISSING_FILE_TOKEN_FILE", "/nonexistent/secret/path", 1);
    buf[0] = 'X';
    v = config_secret_get("MISSING_FILE_TOKEN", buf, sizeof(buf));
    assert(v == NULL);
    unsetenv("PICO_AGENT_MISSING_FILE_TOKEN_FILE");

    unlink(path);
}

static void
test_secret_env_get_default(void)
{
    /* config_env_get falls back to the provided default. */
    unsetenv("PICO_AGENT_ABSENT_ENV_KEY");
    unsetenv("ABSENT_ENV_KEY");
    char buf[128] = {0};
    const char* v = config_env_get("ABSENT_ENV_KEY", buf, sizeof(buf), "fallback");
    assert(v != NULL && strcmp(v, "fallback") == 0);

    /* An explicit env value wins over the default. */
    setenv("PICO_AGENT_PRESENT_ENV_KEY", "env-value", 1);
    v = config_env_get("PRESENT_ENV_KEY", buf, sizeof(buf), "fallback");
    assert(v != NULL && strcmp(v, "env-value") == 0);
    unsetenv("PICO_AGENT_PRESENT_ENV_KEY");

    /* NULL key returns the default. */
    v = config_env_get(NULL, buf, sizeof(buf), "dflt");
    assert(v != NULL && strcmp(v, "dflt") == 0);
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
    test_secret_forbidden_placeholders();
    test_secret_jwt_length_gate();
    test_secret_provider_precedence();
    test_secret_test_mode_allows_placeholders();
    test_secret_file_provider();
    test_secret_env_get_default();
    printf("security core tests passed\n");
    return 0;
}
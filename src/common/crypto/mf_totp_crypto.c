#include "common/crypto/mf_totp_crypto.h"
#include "infrastructure/config/secret.h"
#include "csilk/core/primitives/codec.h"
#include "interfaces/http/middlewares/payload_crypto_middleware.h"
#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <string.h>

#define MF_TOTP_ENC_PREFIX     "enc:v1:"
#define MF_TOTP_ENC_PREFIX_LEN 7U
#define MF_TOTP_GCM_IV_LEN     12U
#define MF_TOTP_GCM_TAG_LEN    16U

bool
mf_totp_secret_is_encrypted(const char* stored)
{
    return stored != NULL && strncmp(stored, MF_TOTP_ENC_PREFIX, MF_TOTP_ENC_PREFIX_LEN) == 0;
}

static int
derive_totp_dek(uint8_t out_key[32])
{
    char        master[512] = {0};
    const char* raw = config_secret_get("TOTP_ENCRYPTION_KEY", master, sizeof(master));
    if (!raw || !raw[0]) {
        raw = config_secret_get("JWT_SECRET", master, sizeof(master));
    }
    if (!raw || !raw[0]) {
        OPENSSL_cleanse(master, sizeof(master));
        return -1;
    }

    static const uint8_t k_salt[] = "pico-agent-totp-aead-salt-v1";
    static const uint8_t k_info_ctr[] = "pico-agent-totp-secret-v1\x01";

    uint8_t      prk[32] = {0};
    unsigned int prk_len = 0;
    uint8_t      okm[32] = {0};
    unsigned int okm_len = 0;
    int          rc = -1;

    if (HMAC(EVP_sha256(),
             k_salt,
             (int)(sizeof(k_salt) - 1U),
             (const unsigned char*)master,
             strlen(master),
             prk,
             &prk_len) &&
        prk_len == 32 &&
        HMAC(EVP_sha256(), prk, 32, k_info_ctr, (int)(sizeof(k_info_ctr) - 1U), okm, &okm_len) &&
        okm_len == 32) {
        memcpy(out_key, okm, 32);
        rc = 0;
    }

    OPENSSL_cleanse(master, sizeof(master));
    OPENSSL_cleanse(prk, sizeof(prk));
    OPENSSL_cleanse(okm, sizeof(okm));
    return rc;
}

static size_t
build_totp_aad(int64_t user_id, uint8_t* aad, size_t aad_cap)
{
    int n = snprintf((char*)aad, aad_cap, "mf:totp:v1:uid:%lld", (long long)user_id);
    if (n <= 0 || (size_t)n >= aad_cap) {
        return 0;
    }
    return (size_t)n;
}

int
mf_totp_secret_encrypt(int64_t user_id, const char* plain_base32, char* out_enc, size_t out_cap)
{
    if (user_id <= 0 || !plain_base32 || !plain_base32[0] || !out_enc || out_cap == 0) {
        return -1;
    }
    out_enc[0] = '\0';

    size_t pt_len = strlen(plain_base32);
    if (pt_len > 128U) {
        return -1;
    }

    uint8_t dek[32] = {0};
    if (derive_totp_dek(dek) != 0) {
        return -1;
    }

    uint8_t iv[MF_TOTP_GCM_IV_LEN];
    if (RAND_bytes(iv, sizeof(iv)) != 1) {
        OPENSSL_cleanse(dek, sizeof(dek));
        return -1;
    }

    uint8_t aad[64];
    size_t  aad_len = build_totp_aad(user_id, aad, sizeof(aad));
    if (aad_len == 0) {
        OPENSSL_cleanse(dek, sizeof(dek));
        OPENSSL_cleanse(iv, sizeof(iv));
        return -1;
    }

    uint8_t packed[MF_TOTP_GCM_IV_LEN + 128U + MF_TOTP_GCM_TAG_LEN];
    memcpy(packed, iv, MF_TOTP_GCM_IV_LEN);

    size_t ct_tag_len = 0;
    int    enc_rc = mf_aes_gcm_encrypt(dek,
                                    iv,
                                    aad,
                                    aad_len,
                                    (const uint8_t*)plain_base32,
                                    pt_len,
                                    packed + MF_TOTP_GCM_IV_LEN,
                                    &ct_tag_len);
    OPENSSL_cleanse(dek, sizeof(dek));
    OPENSSL_cleanse(iv, sizeof(iv));

    if (enc_rc != 0 || ct_tag_len != pt_len + MF_TOTP_GCM_TAG_LEN) {
        OPENSSL_cleanse(packed, sizeof(packed));
        return -1;
    }

    size_t total_bin = MF_TOTP_GCM_IV_LEN + ct_tag_len;
    char   b64[256] = {0};
    csilk_base64url_encode(packed, total_bin, b64);
    OPENSSL_cleanse(packed, sizeof(packed));

    int n = snprintf(out_enc, out_cap, "%s%s", MF_TOTP_ENC_PREFIX, b64);
    OPENSSL_cleanse(b64, sizeof(b64));
    if (n < 0 || (size_t)n >= out_cap) {
        out_enc[0] = '\0';
        return -1;
    }
    return 0;
}

int
mf_totp_secret_decrypt(int64_t user_id, const char* stored, char* out_plain, size_t out_cap)
{
    if (user_id <= 0 || !stored || !stored[0] || !out_plain || out_cap == 0) {
        if (out_plain && out_cap > 0) {
            out_plain[0] = '\0';
        }
        return -1;
    }
    out_plain[0] = '\0';

    if (!mf_totp_secret_is_encrypted(stored)) {
        if (strchr(stored, ':') != NULL) {
            return -1;
        }
        size_t slen = strlen(stored);
        if (slen >= out_cap) {
            return -1;
        }
        memcpy(out_plain, stored, slen + 1U);
        return 0;
    }

    const char* b64 = stored + MF_TOTP_ENC_PREFIX_LEN;
    if (!b64[0]) {
        return -1;
    }

    uint8_t packed[256] = {0};
    int     packed_len = csilk_base64url_decode(b64, packed, sizeof(packed));
    if (packed_len <= (int)(MF_TOTP_GCM_IV_LEN + MF_TOTP_GCM_TAG_LEN)) {
        OPENSSL_cleanse(packed, sizeof(packed));
        return -1;
    }

    uint8_t dek[32] = {0};
    if (derive_totp_dek(dek) != 0) {
        OPENSSL_cleanse(packed, sizeof(packed));
        return -1;
    }

    uint8_t aad[64];
    size_t  aad_len = build_totp_aad(user_id, aad, sizeof(aad));
    if (aad_len == 0) {
        OPENSSL_cleanse(dek, sizeof(dek));
        OPENSSL_cleanse(packed, sizeof(packed));
        return -1;
    }

    const uint8_t* iv = packed;
    const uint8_t* ct_tag = packed + MF_TOTP_GCM_IV_LEN;
    size_t         ct_tag_len = (size_t)packed_len - MF_TOTP_GCM_IV_LEN;
    size_t         pt_len = ct_tag_len - MF_TOTP_GCM_TAG_LEN;
    if (pt_len == 0 || pt_len >= out_cap) {
        OPENSSL_cleanse(dek, sizeof(dek));
        OPENSSL_cleanse(packed, sizeof(packed));
        return -1;
    }

    size_t actual_pt_len = 0;
    int    dec_rc = mf_aes_gcm_decrypt(
        dek, iv, aad, aad_len, ct_tag, ct_tag_len, (uint8_t*)out_plain, &actual_pt_len);
    OPENSSL_cleanse(dek, sizeof(dek));
    OPENSSL_cleanse(packed, sizeof(packed));

    if (dec_rc != 0 || actual_pt_len != pt_len) {
        OPENSSL_cleanse(out_plain, out_cap);
        out_plain[0] = '\0';
        return -1;
    }
    out_plain[actual_pt_len] = '\0';
    return 0;
}

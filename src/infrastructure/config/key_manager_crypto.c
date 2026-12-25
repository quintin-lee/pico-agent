/**
 * @file key_manager_crypto.c
 * @brief RSA public JWK export and asymmetric decryption handlers
 */

#include "infrastructure/config/key_manager.h"
#include "infrastructure/config/key_manager_priv.h"
#include "common/response.h"
#include "csilk/core/primitives/codec.h"
#include "csilk/crypto/cipher.h"
#include "csilk/drivers/cipher.h"

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static int
bn_to_b64url(const BIGNUM* bn, char* out, size_t out_cap)
{
    int            len = BN_num_bytes(bn);
    unsigned char* buf = OPENSSL_malloc((size_t)len);
    if (!buf) {
        return -1;
    }
    BN_bn2bin(bn, buf);

    int   b64_len = EVP_ENCODE_LENGTH(len);
    char* b64 = OPENSSL_malloc((size_t)b64_len);
    if (!b64) {
        OPENSSL_free(buf);
        return -1;
    }

    int enc_len = EVP_EncodeBlock((unsigned char*)b64, buf, len);
    OPENSSL_free(buf);

    size_t j = 0;
    for (int i = 0; i < enc_len && j < out_cap - 1; i++) {
        if (b64[i] == '+') {
            out[j++] = '-';
        } else if (b64[i] == '/') {
            out[j++] = '_';
        } else if (b64[i] != '=') {
            out[j++] = b64[i];
        }
    }
    out[j] = '\0';
    OPENSSL_free(b64);
    return 0;
}

static csilk_json_t*
pem_to_jwk(const char* pem)
{
    BIO* bio = BIO_new_mem_buf(pem, -1);
    if (!bio) {
        return NULL;
    }

    EVP_PKEY* pkey = PEM_read_bio_PUBKEY(bio, NULL, NULL, NULL);
    BIO_free(bio);
    if (!pkey) {
        return NULL;
    }

    BIGNUM* n = NULL;
    BIGNUM* e = NULL;

    if (EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_N, &n) != 1 ||
        EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_RSA_E, &e) != 1) {
        BN_free(n);
        BN_free(e);
        EVP_PKEY_free(pkey);
        return NULL;
    }

    char n_str[512] = {0};
    char e_str[64] = {0};
    if (bn_to_b64url(n, n_str, sizeof(n_str)) != 0 || bn_to_b64url(e, e_str, sizeof(e_str)) != 0) {
        BN_free(n);
        BN_free(e);
        EVP_PKEY_free(pkey);
        return NULL;
    }

    csilk_json_t* jwk = csilk_json_object();
    csilk_json_add_string(jwk, "kty", "RSA");
    csilk_json_add_string(jwk, "n", n_str);
    csilk_json_add_string(jwk, "e", e_str);

    BN_free(n);
    BN_free(e);
    EVP_PKEY_free(pkey);
    return jwk;
}

void
auth_public_key(csilk_ctx_t* c)
{
    char pub_pem[KEY_MANAGER_PRIV_PEM_BUF_CAP] = {0};
    char kid[AUTH_KEY_KID_HEX_LEN + 1] = {0};

    (void)key_manager_priv_copy_active_pub(pub_pem, kid);

    csilk_json_t* jwk = pub_pem[0] ? pem_to_jwk(pub_pem) : NULL;
    if (!jwk) {
        respond_error(c, 500, "Failed to export public key");
        return;
    }
    csilk_json_t* data = csilk_json_object();
    csilk_json_add_object(data, "public_key", jwk);
    csilk_json_add_string(data, "kid", kid);
    csilk_json_add_int(data, "enc_version", 1);
    csilk_json_add_string(data, "enc_mode", auth_key_get_enc_mode_str());
    csilk_json_add_string(data, "alg", "RSA-OAEP-256+A256GCM");
    csilk_json_add_int(data, "server_time", (int64_t)time(NULL));
    respond_ok(c, data);
}

int
auth_key_decrypt_for_kid(const char* kid,
                         const char* ciphertext_b64url,
                         uint8_t*    out_buf,
                         size_t*     out_len)
{
    if (!kid || !kid[0] || !ciphertext_b64url || !out_buf || !out_len || *out_len == 0) {
        return AUTH_KEY_ERR_DECRYPT;
    }

    char   priv_pem[KEY_MANAGER_PRIV_PEM_BUF_CAP];
    size_t priv_len = 0;
    if (key_manager_priv_copy_priv_for_kid(kid, priv_pem, &priv_len) != 0) {
        OPENSSL_cleanse(priv_pem, sizeof(priv_pem));
        return AUTH_KEY_ERR_EXPIRED_KID;
    }

    uint8_t ct_buf[CSILK_RSA_KEY_SIZE];
    int     ct_len = csilk_base64url_decode(ciphertext_b64url, ct_buf, sizeof(ct_buf));
    if (ct_len <= 0) {
        OPENSSL_cleanse(priv_pem, sizeof(priv_pem));
        return AUTH_KEY_ERR_DECRYPT;
    }

    size_t pt_len = *out_len;
    int    rc = csilk_rsa_decrypt(
        priv_pem, priv_len, ct_buf, (size_t)ct_len, (uint8_t*)out_buf, &pt_len);
    OPENSSL_cleanse(priv_pem, sizeof(priv_pem));
    OPENSSL_cleanse(ct_buf, sizeof(ct_buf));
    if (rc != 0 || pt_len == 0) {
        return AUTH_KEY_ERR_DECRYPT;
    }
    *out_len = pt_len;
    return 0;
}

int
auth_key_decrypt(const char* ciphertext_b64url, char* out_buf, size_t* out_len)
{
    if (!ciphertext_b64url || !out_buf || !out_len || *out_len <= 1) {
        return -1;
    }

    uint8_t ct_buf[CSILK_RSA_KEY_SIZE];
    int     ct_len = csilk_base64url_decode(ciphertext_b64url, ct_buf, sizeof(ct_buf));
    if (ct_len <= 0) {
        return -1;
    }

    char   active_priv[KEY_MANAGER_PRIV_PEM_BUF_CAP];
    size_t active_len = 0;
    char   prev_priv[KEY_MANAGER_PRIV_PEM_BUF_CAP];
    size_t prev_len = 0;
    bool   has_active = false;
    bool   has_prev = false;

    key_manager_priv_copy_priv_pair(
        active_priv, &active_len, &has_active, prev_priv, &prev_len, &has_prev);

    size_t pt_len = *out_len - 1;
    int    rc = -1;
    if (has_active) {
        rc = csilk_rsa_decrypt(
            active_priv, active_len, ct_buf, (size_t)ct_len, (uint8_t*)out_buf, &pt_len);
    }
    if ((rc != 0 || pt_len == 0) && has_prev) {
        pt_len = *out_len - 1;
        rc = csilk_rsa_decrypt(
            prev_priv, prev_len, ct_buf, (size_t)ct_len, (uint8_t*)out_buf, &pt_len);
    }

    OPENSSL_cleanse(active_priv, sizeof(active_priv));
    OPENSSL_cleanse(prev_priv, sizeof(prev_priv));
    OPENSSL_cleanse(ct_buf, sizeof(ct_buf));

    if (rc != 0 || pt_len == 0) {
        return -1;
    }
    out_buf[pt_len] = '\0';
    *out_len = pt_len;
    return 0;
}

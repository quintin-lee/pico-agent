#include "application/auth/auth_internal.h"
#include "application/auth/oidc_verify_priv.h"

int
oidc_verify_priv_decode_b64url_alloc(const char* src, uint8_t** out_buf, size_t* out_len)
{
    if (!src || !src[0] || !out_buf || !out_len) {
        return -1;
    }
    size_t   slen = strlen(src);
    size_t   cap = (slen * 3U) / 4U + 16U;
    uint8_t* buf = (uint8_t*)calloc(1, cap + 1U);
    if (!buf) {
        return -1;
    }
    int n = csilk_base64url_decode(src, buf, cap);
    if (n < 0) {
        free(buf);
        return -1;
    }
    buf[n] = '\0';
    *out_buf = buf;
    *out_len = (size_t)n;
    return 0;
}

static EVP_PKEY*
oidc_build_rsa_pkey_from_jwk(const csilk_json_t* jwk)
{
    const char* n_b64 = csilk_json_get_string(jwk, "n");
    const char* e_b64 = csilk_json_get_string(jwk, "e");
    if (!n_b64 || !e_b64) {
        return NULL;
    }
    uint8_t* n_raw = NULL;
    uint8_t* e_raw = NULL;
    size_t   n_len = 0, e_len = 0;
    if (oidc_verify_priv_decode_b64url_alloc(n_b64, &n_raw, &n_len) != 0 ||
        oidc_verify_priv_decode_b64url_alloc(e_b64, &e_raw, &e_len) != 0 || n_len == 0 ||
        e_len == 0) {
        free(n_raw);
        free(e_raw);
        return NULL;
    }

    BIGNUM*         bn_n = BN_bin2bn(n_raw, (int)n_len, NULL);
    BIGNUM*         bn_e = BN_bin2bn(e_raw, (int)e_len, NULL);
    OSSL_PARAM_BLD* bld = OSSL_PARAM_BLD_new();
    OSSL_PARAM*     params = NULL;
    EVP_PKEY_CTX*   pctx = NULL;
    EVP_PKEY*       pkey = NULL;

    if (bn_n && bn_e && bld && OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_N, bn_n) &&
        OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_E, bn_e)) {
        params = OSSL_PARAM_BLD_to_param(bld);
        pctx = params ? EVP_PKEY_CTX_new_from_name(NULL, "RSA", NULL) : NULL;
        if (pctx && EVP_PKEY_fromdata_init(pctx) > 0) {
            if (EVP_PKEY_fromdata(pctx, &pkey, EVP_PKEY_PUBLIC_KEY, params) <= 0) {
                pkey = NULL;
            }
        }
    }

    EVP_PKEY_CTX_free(pctx);
    OSSL_PARAM_free(params);
    OSSL_PARAM_BLD_free(bld);
    BN_free(bn_n);
    BN_free(bn_e);
    free(n_raw);
    free(e_raw);
    return pkey;
}

static EVP_PKEY*
oidc_build_ec_p256_pkey_from_jwk(const csilk_json_t* jwk)
{
    const char* crv = csilk_json_get_string(jwk, "crv");
    const char* x_b64 = csilk_json_get_string(jwk, "x");
    const char* y_b64 = csilk_json_get_string(jwk, "y");
    if (!crv || strcmp(crv, "P-256") != 0 || !x_b64 || !y_b64) {
        return NULL;
    }
    uint8_t* x_raw = NULL;
    uint8_t* y_raw = NULL;
    size_t   x_len = 0, y_len = 0;
    if (oidc_verify_priv_decode_b64url_alloc(x_b64, &x_raw, &x_len) != 0 ||
        oidc_verify_priv_decode_b64url_alloc(y_b64, &y_raw, &y_len) != 0 || x_len == 0 ||
        x_len > 32 || y_len == 0 || y_len > 32) {
        free(x_raw);
        free(y_raw);
        return NULL;
    }

    uint8_t uncompressed[65];
    memset(uncompressed, 0, sizeof(uncompressed));
    uncompressed[0] = 0x04;
    memcpy(uncompressed + 1 + (32 - x_len), x_raw, x_len);
    memcpy(uncompressed + 33 + (32 - y_len), y_raw, y_len);
    free(x_raw);
    free(y_raw);

    OSSL_PARAM_BLD* bld = OSSL_PARAM_BLD_new();
    OSSL_PARAM*     params = NULL;
    EVP_PKEY_CTX*   pctx = NULL;
    EVP_PKEY*       pkey = NULL;

    if (bld && OSSL_PARAM_BLD_push_utf8_string(bld, OSSL_PKEY_PARAM_GROUP_NAME, "prime256v1", 0) &&
        OSSL_PARAM_BLD_push_octet_string(
            bld, OSSL_PKEY_PARAM_PUB_KEY, uncompressed, sizeof(uncompressed))) {
        params = OSSL_PARAM_BLD_to_param(bld);
        pctx = params ? EVP_PKEY_CTX_new_from_name(NULL, "EC", NULL) : NULL;
        if (pctx && EVP_PKEY_fromdata_init(pctx) > 0) {
            if (EVP_PKEY_fromdata(pctx, &pkey, EVP_PKEY_PUBLIC_KEY, params) <= 0) {
                pkey = NULL;
            }
        }
    }

    EVP_PKEY_CTX_free(pctx);
    OSSL_PARAM_free(params);
    OSSL_PARAM_BLD_free(bld);
    return pkey;
}

int
oidc_verify_priv_jws_signature(const char* signing_input,
                               size_t      signing_len,
                               const char* sig_b64,
                               const char* alg,
                               const char* kid,
                               const char* jwks_json)
{
    bool is_rs256 = (strcmp(alg, "RS256") == 0);
    bool is_es256 = (strcmp(alg, "ES256") == 0);
    if (!is_rs256 && !is_es256) {
        return -1;
    }

    csilk_json_t* jwks = csilk_json_parse(jwks_json);
    if (!jwks) {
        return -1;
    }
    const csilk_json_t* keys = csilk_json_get(jwks, "keys");
    if (!keys || !csilk_json_is_array(keys)) {
        csilk_json_free(jwks);
        return -1;
    }

    uint8_t* sig_raw = NULL;
    size_t   sig_raw_len = 0;
    if (oidc_verify_priv_decode_b64url_alloc(sig_b64, &sig_raw, &sig_raw_len) != 0 ||
        sig_raw_len == 0) {
        free(sig_raw);
        csilk_json_free(jwks);
        return -1;
    }

    uint8_t*       verify_sig = sig_raw;
    size_t         verify_sig_len = sig_raw_len;
    unsigned char* der_sig = NULL;

    if (is_es256) {
        if (sig_raw_len != 64) {
            free(sig_raw);
            csilk_json_free(jwks);
            return -1;
        }
        ECDSA_SIG* esig = ECDSA_SIG_new();
        BIGNUM*    r = BN_bin2bn(sig_raw, 32, NULL);
        BIGNUM*    s = BN_bin2bn(sig_raw + 32, 32, NULL);
        if (!esig || !r || !s || ECDSA_SIG_set0(esig, r, s) != 1) {
            if (!esig || ECDSA_SIG_set0(esig, NULL, NULL) == 0) {
                BN_free(r);
                BN_free(s);
            }
            ECDSA_SIG_free(esig);
            free(sig_raw);
            csilk_json_free(jwks);
            return -1;
        }
        int der_len = i2d_ECDSA_SIG(esig, &der_sig);
        ECDSA_SIG_free(esig);
        if (der_len <= 0 || !der_sig) {
            OPENSSL_free(der_sig);
            free(sig_raw);
            csilk_json_free(jwks);
            return -1;
        }
        verify_sig = der_sig;
        verify_sig_len = (size_t)der_len;
    }

    int    verified = -1;
    size_t key_cnt = csilk_json_array_size(keys);
    for (size_t i = 0; i < key_cnt; i++) {
        const csilk_json_t* jwk = csilk_json_array_get(keys, i);
        if (!jwk) {
            continue;
        }
        const char* k_use = csilk_json_get_string(jwk, "use");
        if (k_use && k_use[0] && strcmp(k_use, "sig") != 0) {
            continue;
        }
        const char* k_kid = csilk_json_get_string(jwk, "kid");
        if (kid && kid[0] && (!k_kid || strcmp(k_kid, kid) != 0)) {
            continue;
        }
        const char* k_alg = csilk_json_get_string(jwk, "alg");
        if (k_alg && k_alg[0] && strcmp(k_alg, alg) != 0) {
            continue;
        }
        const char* kty = csilk_json_get_string(jwk, "kty");
        if (!kty) {
            continue;
        }

        EVP_PKEY* pkey = NULL;
        if (is_rs256 && strcmp(kty, "RSA") == 0) {
            pkey = oidc_build_rsa_pkey_from_jwk(jwk);
        } else if (is_es256 && strcmp(kty, "EC") == 0) {
            pkey = oidc_build_ec_p256_pkey_from_jwk(jwk);
        }
        if (!pkey) {
            continue;
        }

        EVP_MD_CTX* mctx = EVP_MD_CTX_new();
        if (mctx && EVP_DigestVerifyInit(mctx, NULL, EVP_sha256(), NULL, pkey) == 1 &&
            EVP_DigestVerify(mctx,
                             verify_sig,
                             verify_sig_len,
                             (const unsigned char*)signing_input,
                             signing_len) == 1) {
            verified = 0;
        }
        EVP_MD_CTX_free(mctx);
        EVP_PKEY_free(pkey);
        if (verified == 0) {
            break;
        }
    }

    if (der_sig) {
        OPENSSL_free(der_sig);
    }
    free(sig_raw);
    csilk_json_free(jwks);
    return verified;
}

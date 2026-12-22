#include "application/auth/auth_internal.h"

static int
oidc_decode_b64url_alloc(const char* src, uint8_t** out_buf, size_t* out_len)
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
    if (oidc_decode_b64url_alloc(n_b64, &n_raw, &n_len) != 0 ||
        oidc_decode_b64url_alloc(e_b64, &e_raw, &e_len) != 0 || n_len == 0 || e_len == 0) {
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
    if (oidc_decode_b64url_alloc(x_b64, &x_raw, &x_len) != 0 ||
        oidc_decode_b64url_alloc(y_b64, &y_raw, &y_len) != 0 || x_len == 0 || x_len > 32 ||
        y_len == 0 || y_len > 32) {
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

static int
oidc_verify_jws_signature(const char* signing_input,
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
    if (oidc_decode_b64url_alloc(sig_b64, &sig_raw, &sig_raw_len) != 0 || sig_raw_len == 0) {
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

int
mf_oauth_generate_random_token(char* out_buf, size_t out_cap)
{
    if (!out_buf || out_cap < 45U) {
        return -1;
    }
    uint8_t raw[32];
    if (RAND_bytes(raw, sizeof(raw)) != 1) {
        return -1;
    }
    csilk_base64url_encode(raw, sizeof(raw), out_buf);
    OPENSSL_cleanse(raw, sizeof(raw));
    return 0;
}

int
mf_oauth_pkce_s256_challenge(const char* verifier, char* out_challenge, size_t out_cap)
{
    if (!verifier || !verifier[0] || !out_challenge || out_cap < 45U) {
        return -1;
    }
    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char*)verifier, strlen(verifier), digest);
    csilk_base64url_encode(digest, sizeof(digest), out_challenge);
    OPENSSL_cleanse(digest, sizeof(digest));
    return 0;
}

int
auth_oidc_verify_id_token_ex(const char* id_token,
                             const char* expected_client_id,
                             const char* expected_issuer,
                             const char* expected_nonce,
                             const char* jwks_json,
                             int64_t     now_ts,
                             char*       out_sub,
                             size_t      sub_cap,
                             char*       out_username,
                             size_t      un_cap)
{
    if (!id_token || !id_token[0] || !out_sub || sub_cap == 0) {
        return -1;
    }
    out_sub[0] = '\0';
    if (out_username && un_cap > 0) {
        out_username[0] = '\0';
    }

    const char* dot1 = strchr(id_token, '.');
    if (!dot1 || dot1 == id_token) {
        return -1;
    }
    const char* dot2 = strchr(dot1 + 1, '.');
    if (!dot2 || dot2 == dot1 + 1 || !dot2[1] || strchr(dot2 + 1, '.') != NULL) {
        return -1;
    }

    size_t hdr_len = (size_t)(dot1 - id_token);
    size_t pay_len = (size_t)(dot2 - (dot1 + 1));
    char*  hdr_b64 = (char*)malloc(hdr_len + 1);
    char*  pay_b64 = (char*)malloc(pay_len + 1);
    if (!hdr_b64 || !pay_b64) {
        free(hdr_b64);
        free(pay_b64);
        return -1;
    }
    memcpy(hdr_b64, id_token, hdr_len);
    hdr_b64[hdr_len] = '\0';
    memcpy(pay_b64, dot1 + 1, pay_len);
    pay_b64[pay_len] = '\0';

    uint8_t* hdr_raw = NULL;
    uint8_t* pay_raw = NULL;
    size_t   hdr_raw_len = 0, pay_raw_len = 0;
    int      dec_rc = oidc_decode_b64url_alloc(hdr_b64, &hdr_raw, &hdr_raw_len);
    int      dec_rc2 = oidc_decode_b64url_alloc(pay_b64, &pay_raw, &pay_raw_len);
    free(hdr_b64);
    free(pay_b64);
    if (dec_rc != 0 || dec_rc2 != 0) {
        free(hdr_raw);
        free(pay_raw);
        return -1;
    }

    csilk_json_t* hdr = csilk_json_parse((const char*)hdr_raw);
    csilk_json_t* pay = csilk_json_parse((const char*)pay_raw);
    free(hdr_raw);
    free(pay_raw);
    if (!hdr || !pay) {
        if (hdr) {
            csilk_json_free(hdr);
        }
        if (pay) {
            csilk_json_free(pay);
        }
        return -1;
    }

    const char* alg = csilk_json_get_string(hdr, "alg");
    const char* kid = csilk_json_get_string(hdr, "kid");
    if (!alg || !alg[0] || strcasecmp(alg, "none") == 0) {
        csilk_json_free(hdr);
        csilk_json_free(pay);
        return -1;
    }

    if (jwks_json && jwks_json[0]) {
        if (oidc_verify_jws_signature(
                id_token, (size_t)(dot2 - id_token), dot2 + 1, alg, kid, jwks_json) != 0) {
            csilk_json_free(hdr);
            csilk_json_free(pay);
            return -1;
        }
    }

    const char* sub = csilk_json_get_string(pay, "sub");
    if (!sub || !sub[0]) {
        csilk_json_free(hdr);
        csilk_json_free(pay);
        return -1;
    }

    const csilk_json_t* exp_v = csilk_json_get(pay, "exp");
    if (!exp_v || !csilk_json_is_number(exp_v)) {
        csilk_json_free(hdr);
        csilk_json_free(pay);
        return -1;
    }
    int64_t exp_ts = (int64_t)csilk_json_number_value(exp_v);
    int64_t eff_now = (now_ts > 0) ? now_ts : (int64_t)time(NULL);
    if (exp_ts + 60 < eff_now) {
        csilk_json_free(hdr);
        csilk_json_free(pay);
        return -1;
    }

    if (expected_issuer && expected_issuer[0]) {
        const char* iss = csilk_json_get_string(pay, "iss");
        if (!iss || strcmp(iss, expected_issuer) != 0) {
            csilk_json_free(hdr);
            csilk_json_free(pay);
            return -1;
        }
    }

    if (expected_client_id && expected_client_id[0]) {
        const csilk_json_t* aud_v = csilk_json_get(pay, "aud");
        bool                aud_ok = false;
        size_t              aud_cnt = 0;
        if (aud_v && csilk_json_is_string(aud_v)) {
            const char* a = csilk_json_string_value(aud_v);
            aud_ok = (a && strcmp(a, expected_client_id) == 0);
            aud_cnt = 1;
        } else if (aud_v && csilk_json_is_array(aud_v)) {
            aud_cnt = csilk_json_array_size(aud_v);
            for (size_t i = 0; i < aud_cnt; i++) {
                const csilk_json_t* elem = csilk_json_array_get(aud_v, i);
                if (elem && csilk_json_is_string(elem)) {
                    const char* a = csilk_json_string_value(elem);
                    if (a && strcmp(a, expected_client_id) == 0) {
                        aud_ok = true;
                        break;
                    }
                }
            }
        }
        if (!aud_ok) {
            csilk_json_free(hdr);
            csilk_json_free(pay);
            return -1;
        }
        if (aud_cnt > 1) {
            const char* azp = csilk_json_get_string(pay, "azp");
            if (!azp || !azp[0] || strcmp(azp, expected_client_id) != 0) {
                csilk_json_free(hdr);
                csilk_json_free(pay);
                return -1;
            }
        }
    }

    if (expected_nonce && expected_nonce[0]) {
        const char* tok_nonce = csilk_json_get_string(pay, "nonce");
        size_t      exp_nlen = strlen(expected_nonce);
        if (!tok_nonce || strlen(tok_nonce) != exp_nlen ||
            CRYPTO_memcmp(tok_nonce, expected_nonce, exp_nlen) != 0) {
            csilk_json_free(hdr);
            csilk_json_free(pay);
            return -1;
        }
    }

    snprintf(out_sub, sub_cap, "%s", sub);
    if (out_username && un_cap > 0) {
        const char* pref = csilk_json_get_string(pay, "preferred_username");
        const char* email = csilk_json_get_string(pay, "email");
        const char* name = csilk_json_get_string(pay, "name");
        const char* pick = (pref && pref[0])
                               ? pref
                               : ((email && email[0]) ? email : ((name && name[0]) ? name : sub));
        snprintf(out_username, un_cap, "%s", pick);
    }

    csilk_json_free(hdr);
    csilk_json_free(pay);
    return 0;
}

int
auth_oidc_verify_id_token(const char* id_token,
                          const char* expected_client_id,
                          const char* expected_issuer,
                          const char* jwks_json,
                          int64_t     now_ts,
                          char*       out_sub,
                          size_t      sub_cap,
                          char*       out_username,
                          size_t      un_cap)
{
    return auth_oidc_verify_id_token_ex(id_token,
                                        expected_client_id,
                                        expected_issuer,
                                        NULL,
                                        jwks_json,
                                        now_ts,
                                        out_sub,
                                        sub_cap,
                                        out_username,
                                        un_cap);
}

int
mf_auth_oidc_http_request(const char*        url,
                          const char*        post_body,
                          struct curl_slist* extra_headers,
                          bool               allow_local,
                          char**             out_body)
{
    if (!url || !url[0] || !out_body) {
        return -1;
    }
    *out_body = NULL;

    char resolve_entry[320] = {0};
    if (mf_http_validate_and_resolve_url(
            url, 0, allow_local, false, resolve_entry, sizeof(resolve_entry)) != 0) {
        return -1;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        return -1;
    }

    struct curl_slist* resolve_list =
        mf_http_curl_apply_security(curl, resolve_entry[0] ? resolve_entry : NULL, NULL, false);

    mf_curl_buf_t buf = {.data = (char*)malloc(8192),
                         .size = 0,
                         .cap = 8192,
                         .max_bytes = MF_CURL_MAX_1MB,
                         .overflow = false};
    if (!buf.data) {
        curl_slist_free_all(resolve_list);
        curl_easy_cleanup(curl);
        return -1;
    }
    buf.data[0] = '\0';

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, mf_curl_bounded_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    if (extra_headers) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, extra_headers);
    }
    if (post_body) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_body);
    } else {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    }

    CURLcode res = curl_easy_perform(curl);
    long     http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(resolve_list);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || buf.overflow || http_code != 200 || buf.size == 0) {
        free(buf.data);
        return -1;
    }

    *out_body = buf.data;
    return 0;
}

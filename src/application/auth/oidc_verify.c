#include "application/auth/auth_internal.h"
#include "application/auth/oidc_verify_priv.h"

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
    int      dec_rc = oidc_verify_priv_decode_b64url_alloc(hdr_b64, &hdr_raw, &hdr_raw_len);
    int      dec_rc2 = oidc_verify_priv_decode_b64url_alloc(pay_b64, &pay_raw, &pay_raw_len);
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
        if (oidc_verify_priv_jws_signature(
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

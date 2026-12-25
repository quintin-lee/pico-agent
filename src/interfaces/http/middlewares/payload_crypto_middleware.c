/**
 * @file payload_crypto_middleware.c
 * @brief Global API hybrid encryption middleware implementation (RSA-OAEP-SHA256 + AES-256-GCM)
 */

#include "interfaces/http/middlewares/payload_crypto_middleware.h"
#include "common/request_body.h"
#include "common/response.h"
#include "infrastructure/config/key_manager.h"
#include "csilk/core/primitives/codec.h"
#include "interfaces/http/middlewares/payload_crypto_state.h"
#include <ctype.h>
#include <errno.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define MF_GCM_IV_LEN 12
#define MF_GCM_TAG_LEN 16
#define MF_ENC_TS_SKEW_SEC 60
#define MF_MFEC_HDR_LEN 17 /* "MFEC"(4) + ver(1) + iv(12) */

/* =========================================================================
 * Request / Response Envelope Processing
 * ========================================================================= */

static bool
is_exempt_request(const char* method, const char* path)
{
    if (method && strcasecmp(method, "OPTIONS") == 0) {
        return true;
    }
    if (!path) {
        return true;
    }
    if (strcmp(path, "/healthz") == 0 || strcmp(path, "/api/auth/public-key") == 0 ||
        strcmp(path, "/mcp") == 0) {
        return true;
    }
    if (strncmp(path, "/api/auth/oauth/", 16) == 0) {
        return true;
    }
    return false;
}

static bool
parse_strict_i64(const char* s, int64_t* out)
{
    if (!s || !s[0]) {
        return false;
    }
    errno = 0;
    char*     end = NULL;
    long long val = strtoll(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        return false;
    }
    *out = (int64_t)val;
    return true;
}

static size_t
b64url_encoded_cap(size_t raw_len)
{
    return ((raw_len + 2) / 3) * 4 + 1;
}

static int
decrypt_query_header(csilk_ctx_t* c, const mf_enc_ctx_t* enc, const char* enc_query)
{
    size_t   q_b64_len = strlen(enc_query);
    size_t   raw_cap = (q_b64_len * 3) / 4 + 4;
    uint8_t* raw = (uint8_t*)malloc(raw_cap);
    if (!raw) {
        return -1;
    }

    int raw_len = csilk_base64url_decode(enc_query, raw, raw_cap);
    if (raw_len < MF_GCM_IV_LEN + MF_GCM_TAG_LEN) {
        free(raw);
        return -1;
    }

    char aad[512];
    int  aad_len = snprintf(aad,
                            sizeof(aad),
                            "v1|qry|%s|%s|%s|%s|%s",
                            enc->method,
                            enc->path,
                            enc->ts_str,
                            enc->nonce,
                            enc->kid);
    if (aad_len <= 0 || (size_t)aad_len >= sizeof(aad)) {
        free(raw);
        return -1;
    }

    size_t pt_cap = (size_t)raw_len - MF_GCM_IV_LEN - MF_GCM_TAG_LEN + 1;
    char*  plain_qs = (char*)malloc(pt_cap);
    if (!plain_qs) {
        free(raw);
        return -1;
    }

    size_t pt_len = 0;
    int    rc = mf_aes_gcm_decrypt(enc->dek,
                                   raw,
                                   (const uint8_t*)aad,
                                   (size_t)aad_len,
                                   raw + MF_GCM_IV_LEN,
                                   (size_t)raw_len - MF_GCM_IV_LEN,
                                   (uint8_t*)plain_qs,
                                   &pt_len);
    free(raw);
    if (rc != 0) {
        free(plain_qs);
        return -1;
    }
    plain_qs[pt_len] = '\0';
    csilk_parse_query(c, plain_qs);
    OPENSSL_cleanse(plain_qs, pt_len);
    free(plain_qs);
    return 0;
}

static int
decrypt_request_body(csilk_ctx_t* c, mf_enc_ctx_t* enc, const char* raw_body, size_t raw_len)
{
    char aad[512];
    int  aad_len = snprintf(aad,
                            sizeof(aad),
                            "v1|req|%s|%s|%s|%s|%s",
                            enc->method,
                            enc->path,
                            enc->ts_str,
                            enc->nonce,
                            enc->kid);
    if (aad_len <= 0 || (size_t)aad_len >= sizeof(aad)) {
        return -1;
    }

    const char* ct_header = csilk_ctx_get_header(c, "Content-Type");
    if (ct_header && strstr(ct_header, "application/vnd.pico-agent.enc-bin") != NULL) {
        if (raw_len < MF_MFEC_HDR_LEN + MF_GCM_TAG_LEN || memcmp(raw_body, "MFEC", 4) != 0 ||
            (uint8_t)raw_body[4] != 0x01) {
            return -1;
        }
        const uint8_t* iv = (const uint8_t*)raw_body + 5;
        const uint8_t* ct = (const uint8_t*)raw_body + MF_MFEC_HDR_LEN;
        size_t         ct_len = raw_len - MF_MFEC_HDR_LEN;
        size_t         pt_cap = ct_len - MF_GCM_TAG_LEN + 1;
        char*          plain = (char*)malloc(pt_cap);
        if (!plain) {
            return -1;
        }
        size_t pt_len = 0;
        if (mf_aes_gcm_decrypt(
                enc->dek, iv, (const uint8_t*)aad, (size_t)aad_len, ct, ct_len, (uint8_t*)plain,
                &pt_len) != 0) {
            free(plain);
            return -1;
        }
        plain[pt_len] = '\0';
        enc->req_plain_body = plain;
        enc->req_plain_len = pt_len;
        enc->is_binary_req = true;
        const char* orig_ct = csilk_ctx_get_header(c, "X-Enc-Orig-Type");
        if (orig_ct && orig_ct[0]) {
            snprintf(enc->orig_content_type, sizeof(enc->orig_content_type), "%s", orig_ct);
        }
        return 0;
    }

    csilk_json_t* env = csilk_json_parse_len(raw_body, raw_len);
    if (!env) {
        return -1;
    }
    const char* iv_b64 = csilk_json_get_string(env, "iv");
    const char* ct_b64 = csilk_json_get_string(env, "ct");
    if (!iv_b64 || !ct_b64) {
        csilk_json_free(env);
        return -1;
    }

    uint8_t iv[MF_GCM_IV_LEN];
    if (csilk_base64url_decode(iv_b64, iv, sizeof(iv)) != MF_GCM_IV_LEN) {
        csilk_json_free(env);
        return -1;
    }

    size_t   ct_b64_len = strlen(ct_b64);
    size_t   ct_cap = (ct_b64_len * 3) / 4 + 4;
    uint8_t* ct_buf = (uint8_t*)malloc(ct_cap);
    if (!ct_buf) {
        csilk_json_free(env);
        return -1;
    }

    int ct_len = csilk_base64url_decode(ct_b64, ct_buf, ct_cap);
    csilk_json_free(env);
    if (ct_len < MF_GCM_TAG_LEN) {
        free(ct_buf);
        return -1;
    }

    size_t pt_cap = (size_t)ct_len - MF_GCM_TAG_LEN + 1;
    char*  plain = (char*)malloc(pt_cap);
    if (!plain) {
        free(ct_buf);
        return -1;
    }

    size_t pt_len = 0;
    int    rc = mf_aes_gcm_decrypt(enc->dek,
                                   iv,
                                   (const uint8_t*)aad,
                                   (size_t)aad_len,
                                   ct_buf,
                                   (size_t)ct_len,
                                   (uint8_t*)plain,
                                   &pt_len);
    free(ct_buf);
    if (rc != 0) {
        free(plain);
        return -1;
    }
    plain[pt_len] = '\0';
    enc->req_plain_body = plain;
    enc->req_plain_len = pt_len;
    return 0;
}

static void
fail_closed_resp(csilk_ctx_t* c)
{
    static const char err_body[] = "{\"code\":500,\"message\":\"Response encryption failed\"}";
    csilk_status(c, CSILK_STATUS_INTERNAL_SERVER_ERROR);
    csilk_ctx_set_header(c, "Content-Type", "application/json");
    csilk_ctx_set_response_body_ex(c, err_body, sizeof(err_body) - 1, CSILK_OWN_BORROWED);
}

static void
encrypt_response_payload(csilk_ctx_t* c, const mf_enc_ctx_t* enc)
{
    if (!c || !enc || enc->sse_active || csilk_ctx_get_file_fd(c) >= 0) return;
    size_t      resp_len = 0;
    const char* resp_body = csilk_ctx_get_response_body(c, &resp_len);
    if (!resp_body || resp_len == 0) return;
    uint8_t resp_iv[MF_GCM_IV_LEN];
    char    aad[512];
    int     aad_len = snprintf(aad, sizeof(aad), "v1|res|%s|%s|%s|%s", enc->method, enc->path, enc->ts_str, enc->nonce);
    if (RAND_bytes(resp_iv, sizeof(resp_iv)) != 1 || aad_len <= 0 || (size_t)aad_len >= sizeof(aad)) {
        fail_closed_resp(c); return;
    }
    const char* resp_ct = csilk_ctx_get_response_header(c, "Content-Type");
    bool        is_json = (!resp_ct || strstr(resp_ct, "application/json") != NULL);
    if (is_json) {
        uint8_t* ct_buf = (uint8_t*)malloc(resp_len + MF_GCM_TAG_LEN);
        size_t   ct_len = 0;
        if (!ct_buf || mf_aes_gcm_encrypt(enc->dek, resp_iv, (const uint8_t*)aad, (size_t)aad_len,
                                          (const uint8_t*)resp_body, resp_len, ct_buf, &ct_len) != 0) {
            free(ct_buf); fail_closed_resp(c); return;
        }
        char   iv_b64[32];
        size_t ct_b64_cap = b64url_encoded_cap(ct_len);
        char*  ct_b64 = (char*)malloc(ct_b64_cap);
        if (!ct_b64) { free(ct_buf); fail_closed_resp(c); return; }
        csilk_base64url_encode(resp_iv, sizeof(resp_iv), iv_b64);
        csilk_base64url_encode(ct_buf, ct_len, ct_b64);
        free(ct_buf);
        size_t json_cap = strlen(ct_b64) + 64;
        char*  json_buf = (char*)malloc(json_cap);
        if (!json_buf) { free(ct_b64); fail_closed_resp(c); return; }
        int jlen = snprintf(json_buf, json_cap, "{\"iv\":\"%s\",\"ct\":\"%s\"}", iv_b64, ct_b64);
        free(ct_b64);
        if (jlen <= 0 || (size_t)jlen >= json_cap) { free(json_buf); fail_closed_resp(c); return; }
        csilk_ctx_set_response_body_ex(c, json_buf, (size_t)jlen, CSILK_OWN_HEAP);
        csilk_ctx_set_header(c, "X-Enc-Version", "1");
        csilk_ctx_set_header(c, "Content-Type", "application/vnd.pico-agent.enc+json");
    } else {
        size_t   bin_cap = MF_MFEC_HDR_LEN + resp_len + MF_GCM_TAG_LEN, ct_len = 0;
        uint8_t* bin_buf = (uint8_t*)malloc(bin_cap);
        if (!bin_buf) { fail_closed_resp(c); return; }
        memcpy(bin_buf, "MFEC", 4);
        bin_buf[4] = 0x01;
        memcpy(bin_buf + 5, resp_iv, MF_GCM_IV_LEN);
        if (mf_aes_gcm_encrypt(enc->dek, resp_iv, (const uint8_t*)aad, (size_t)aad_len,
                               (const uint8_t*)resp_body, resp_len, bin_buf + MF_MFEC_HDR_LEN, &ct_len) != 0) {
            free(bin_buf); fail_closed_resp(c); return;
        }
        csilk_ctx_set_response_body_ex(c, (const char*)bin_buf, MF_MFEC_HDR_LEN + ct_len, CSILK_OWN_HEAP);
        csilk_ctx_set_header(c, "X-Enc-Version", "1");
        if (resp_ct && resp_ct[0]) csilk_ctx_set_header(c, "X-Enc-Orig-Type", resp_ct);
        csilk_ctx_set_header(c, "Content-Type", "application/vnd.pico-agent.enc-bin");
    }
}

void
payload_crypto_middleware(csilk_ctx_t* c)
{
    if (!c) {
        return;
    }
    mf_enc_mode_t mode = auth_key_get_enc_mode();
    const char*   method = csilk_ctx_get_method(c);
    const char*   path = csilk_ctx_get_path(c);

    if (mode == MF_ENC_MODE_OFF || is_exempt_request(method, path)) {
        csilk_next(c);
        return;
    }

    const char* enc_ver = csilk_ctx_get_header(c, "X-Enc-Version");
    if (!enc_ver || !enc_ver[0]) {
        if (mode == MF_ENC_MODE_REQUIRED) {
            respond_error(c, 1012, "ENCRYPTION_REQUIRED");
            csilk_abort(c);
            return;
        }
        csilk_next(c);
        return;
    }

    char client_ip[64];
    mf_effective_client_ip(c, client_ip, sizeof(client_ip));
    if (mf_ip_is_penalized(client_ip)) {
        csilk_ctx_set_header(c, "Retry-After", "60");
        csilk_respond_fail(c, 429, 429, "RATE_LIMITED");
        csilk_abort(c);
        return;
    }

    if (strcmp(enc_ver, "1") != 0) {
        mf_ip_record_decrypt_failure(client_ip);
        respond_error(c, 1013, "DECRYPT_FAILED");
        csilk_abort(c);
        return;
    }

    const char* kid = csilk_ctx_get_header(c, "X-Enc-Kid");
    const char* enc_key = csilk_ctx_get_header(c, "X-Enc-Key");
    const char* ts_hdr = csilk_ctx_get_header(c, "X-Enc-Ts");
    const char* nonce = csilk_ctx_get_header(c, "X-Enc-Nonce");
    if (!kid || !kid[0] || !enc_key || !enc_key[0] || !ts_hdr || !ts_hdr[0] || !nonce ||
        !nonce[0] || strlen(kid) >= 32 || strlen(nonce) >= 64 || strlen(ts_hdr) >= 32) {
        mf_ip_record_decrypt_failure(client_ip);
        respond_error(c, 1013, "DECRYPT_FAILED");
        csilk_abort(c);
        return;
    }

    if (!auth_key_has_valid_kid(kid)) {
        respond_error(c, 1010, "KEY_EXPIRED");
        csilk_abort(c);
        return;
    }

    int64_t ts_val = 0;
    if (!parse_strict_i64(ts_hdr, &ts_val) || llabs((int64_t)time(NULL) - ts_val) > MF_ENC_TS_SKEW_SEC) {
        respond_error(c, 1011, "REPLAY_OR_CLOCK_SKEW");
        csilk_abort(c);
        return;
    }

    if (mf_nonce_exists(kid, nonce)) {
        respond_error(c, 1011, "REPLAY_OR_CLOCK_SKEW");
        csilk_abort(c);
        return;
    }

    uint8_t dek_buf[256];
    size_t  dek_len = sizeof(dek_buf);
    int     krc = auth_key_decrypt_for_kid(kid, enc_key, dek_buf, &dek_len);
    if (krc == AUTH_KEY_ERR_EXPIRED_KID) {
        OPENSSL_cleanse(dek_buf, sizeof(dek_buf));
        respond_error(c, 1010, "KEY_EXPIRED");
        csilk_abort(c);
        return;
    }
    if (krc != 0 || dek_len != MF_ENC_DEK_LEN) {
        OPENSSL_cleanse(dek_buf, sizeof(dek_buf));
        mf_ip_record_decrypt_failure(client_ip);
        respond_error(c, 1013, "DECRYPT_FAILED");
        csilk_abort(c);
        return;
    }

    mf_enc_ctx_t* enc_ctx = (mf_enc_ctx_t*)calloc(1, sizeof(*enc_ctx));
    if (!enc_ctx) {
        OPENSSL_cleanse(dek_buf, sizeof(dek_buf));
        respond_error(c, 500, "Internal error");
        csilk_abort(c);
        return;
    }
    memcpy(enc_ctx->dek, dek_buf, MF_ENC_DEK_LEN);
    OPENSSL_cleanse(dek_buf, sizeof(dek_buf));

    const char* m = method ? method : "GET";
    size_t      mi = 0;
    for (; m[mi] && mi + 1 < sizeof(enc_ctx->method); mi++) {
        enc_ctx->method[mi] = (char)toupper((unsigned char)m[mi]);
    }
    enc_ctx->method[mi] = '\0';
    snprintf(enc_ctx->path, sizeof(enc_ctx->path), "%s", path);
    snprintf(enc_ctx->ts_str, sizeof(enc_ctx->ts_str), "%s", ts_hdr);
    snprintf(enc_ctx->nonce, sizeof(enc_ctx->nonce), "%s", nonce);
    snprintf(enc_ctx->kid, sizeof(enc_ctx->kid), "%s", kid);

    const char* enc_query = csilk_ctx_get_header(c, "X-Enc-Query");
    if (enc_query && enc_query[0]) {
        if (decrypt_query_header(c, enc_ctx, enc_query) != 0) {
            mf_enc_ctx_free(enc_ctx);
            mf_ip_record_decrypt_failure(client_ip);
            respond_error(c, 1013, "DECRYPT_FAILED");
            csilk_abort(c);
            return;
        }
    }

    size_t      raw_len = 0;
    const char* raw_body = csilk_ctx_get_body(c, &raw_len);
    if (raw_body && raw_len > 0) {
        if (decrypt_request_body(c, enc_ctx, raw_body, raw_len) != 0) {
            mf_enc_ctx_free(enc_ctx);
            mf_ip_record_decrypt_failure(client_ip);
            respond_error(c, 1013, "DECRYPT_FAILED");
            csilk_abort(c);
            return;
        }
    }

    int nrc = mf_nonce_check_and_insert_ex(kid, nonce);
    if (nrc != 0) {
        mf_enc_ctx_free(enc_ctx);
        if (nrc == -2) {
            csilk_ctx_set_header(c, "Retry-After", "5");
            csilk_respond_fail(c, 429, 429, "RATE_LIMITED");
        } else {
            respond_error(c, 1011, "REPLAY_OR_CLOCK_SKEW");
        }
        csilk_abort(c);
        return;
    }

    csilk_ctx_set_ex(c, MF_ENC_CTX_KEY, enc_ctx, mf_enc_ctx_free);
    csilk_next(c);
    if (csilk_is_async(c)) {
        return;
    }
    mf_enc_ctx_t* enc_after = mf_enc_ctx_get(c);
    if (enc_after) {
        encrypt_response_payload(c, enc_after);
    }
}

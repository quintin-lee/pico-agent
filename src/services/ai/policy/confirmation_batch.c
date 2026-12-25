#include "services/ai/policy/confirmation_priv.h"
#include <inttypes.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void
ai_confirmation_hash_batch_actions(const csilk_json_t* actions_array,
                                   char*               out_hash,
                                   size_t              out_hash_sz)
{
    if (!out_hash || out_hash_sz < 65) {
        return;
    }
    if (!actions_array || !csilk_json_is_array(actions_array)) {
        strncpy(out_hash,
                "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                out_hash_sz - 1);
        out_hash[64] = '\0';
        return;
    }

    size_t n = csilk_json_array_size(actions_array);
    if (n == 0) {
        strncpy(out_hash,
                "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                out_hash_sz - 1);
        out_hash[64] = '\0';
        return;
    }

    /* Compute a 64-byte hex hash for each action item, joined by ':', total length 65 * n */
    size_t buf_sz = n * 65 + 1;
    char*  concat_buf = (char*)malloc(buf_sz);
    if (!concat_buf) {
        strncpy(out_hash,
                "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                out_hash_sz - 1);
        out_hash[64] = '\0';
        return;
    }
    concat_buf[0] = '\0';

    size_t pos = 0;
    for (size_t i = 0; i < n && pos + 1 < buf_sz; i++) {
        const csilk_json_t* item = csilk_json_array_get(actions_array, i);
        char                item_hash[65] = {0};
        ai_confirmation_hash_args(item, item_hash, sizeof(item_hash));
        int w = snprintf(concat_buf + pos, buf_sz - pos, "%s%s", i > 0 ? ":" : "", item_hash);
        if (w > 0) {
            pos += ((size_t)w < buf_sz - pos) ? (size_t)w : (buf_sz - pos - 1);
        }
    }

    unsigned char md[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char*)concat_buf, pos, md);
    free(concat_buf);

    static const char* hex = "0123456789abcdef";
    for (size_t i = 0; i < SHA256_DIGEST_LENGTH; i++) {
        out_hash[i * 2] = hex[md[i] >> 4];
        out_hash[i * 2 + 1] = hex[md[i] & 0xf];
    }
    out_hash[64] = '\0';
}

char*
ai_confirmation_create_batch_token(int64_t             user_id,
                                   int64_t             session_id,
                                   const csilk_json_t* actions_array,
                                   ai_risk_level_t     risk,
                                   int                 ttl_seconds)
{
    if (!actions_array) {
        return NULL;
    }
    if (ttl_seconds == 0) {
        ttl_seconds = CONFIRMATION_DEFAULT_TTL_SEC;
    }

    int64_t now = (int64_t)time(NULL);
    int64_t exp = now + ttl_seconds;

    char batch_hash[65] = {0};
    ai_confirmation_hash_batch_actions(actions_array, batch_hash, sizeof(batch_hash));

    /* Generate a random high-entropy Nonce */
    char nonce[40];
    if (confirmation_priv_generate_nonce_csprng(now, nonce, sizeof(nonce)) != 0) {
        return NULL;
    }

    /* Canonical payload string: batch_v1|%lld|%lld|%s|%d|%lld|%s|%lld */
    char canonical[512];
    snprintf(canonical,
             sizeof(canonical),
             "batch_v1|%lld|%lld|%s|%d|%lld|%s|%lld",
             (long long)user_id,
             (long long)session_id,
             batch_hash,
             (int)risk,
             (long long)now,
             nonce,
             (long long)exp);

    const char* secret = ai_confirmation_get_secret();
    if (!secret || secret[0] == '\0') {
        return NULL;
    }
    char mac[SHA256_DIGEST_LENGTH * 2 + 1];
    if (!confirmation_priv_compute_hmac_hex(canonical, secret, mac, sizeof(mac))) {
        return NULL;
    }

    /* Return format: mf_batch_v1.<canonical>.<mac> */
    size_t out_sz = strlen(canonical) + strlen(mac) + 32;
    char*  token = (char*)malloc(out_sz);
    if (!token) {
        return NULL;
    }
    snprintf(token, out_sz, "mf_batch_v1.%s.%s", canonical, mac);
    return token;
}

ai_confirmation_status_t
ai_confirmation_verify_and_consume_batch(int64_t             user_id,
                                         int64_t             session_id,
                                         const csilk_json_t* actions_array,
                                         const char*         token)
{
    if (!token || !token[0] || !actions_array) {
        return AI_CONFIRM_ERR_FORMAT;
    }

    /* 1. Check the token prefix structure (mf_batch_v1.) */
    if (strncmp(token, "mf_batch_v1.", 12) != 0) {
        return AI_CONFIRM_ERR_FORMAT;
    }

    const char* payload_start = token + 12;
    const char* last_dot = strrchr(payload_start, '.');
    if (!last_dot || last_dot == payload_start) {
        return AI_CONFIRM_ERR_FORMAT;
    }

    size_t canonical_len = (size_t)(last_dot - payload_start);
    char   canonical[512];
    if (canonical_len >= sizeof(canonical)) {
        return AI_CONFIRM_ERR_FORMAT;
    }
    memcpy(canonical, payload_start, canonical_len);
    canonical[canonical_len] = '\0';

    const char* signature = last_dot + 1;

    /* 2. Constant-time signature verification (Constant-time comparison) */
    const char* secret = ai_confirmation_get_secret();
    if (!secret || secret[0] == '\0') {
        return AI_CONFIRM_ERR_SIGNATURE;
    }
    char expected_mac[SHA256_DIGEST_LENGTH * 2 + 1];
    if (!confirmation_priv_compute_hmac_hex(
            canonical, secret, expected_mac, sizeof(expected_mac))) {
        return AI_CONFIRM_ERR_SIGNATURE;
    }

    size_t sig_len = strlen(signature);
    if (sig_len != strlen(expected_mac)) {
        return AI_CONFIRM_ERR_SIGNATURE;
    }
    if (ai_confirmation_constant_time_memcmp(signature, expected_mac, sig_len) != 0) {
        return AI_CONFIRM_ERR_SIGNATURE;
    }

    /* 3. Parse payload fields: batch_v1|uid|sid|batch_hash|risk|timestamp|nonce|exp */
    int64_t tok_uid = 0, tok_sid = 0, tok_ts = 0, tok_exp = 0;
    char    tok_hash[65] = {0}, tok_nonce[64] = {0};
    int     tok_risk = 0;

    int parsed = sscanf(canonical,
                        "batch_v1|%" SCNd64 "|%" SCNd64 "|%64[^|]|%d|%" SCNd64 "|%63[^|]|%" SCNd64,
                        &tok_uid,
                        &tok_sid,
                        tok_hash,
                        &tok_risk,
                        &tok_ts,
                        tok_nonce,
                        &tok_exp);
    if (parsed != 7) {
        return AI_CONFIRM_ERR_FORMAT;
    }

    /* 4. Expiration check (Expiration) */
    int64_t now = (int64_t)time(NULL);
    if (tok_exp <= now) {
        return AI_CONFIRM_ERR_EXPIRED;
    }

    /* 5. User identity isolation check (User isolation) */
    if (tok_uid != user_id) {
        return AI_CONFIRM_ERR_USER_MISMATCH;
    }

    /* 5b. Strict session binding check (Session isolation) */
    if (tok_sid != session_id) {
        return AI_CONFIRM_ERR_SESSION_MISMATCH;
    }

    /* 6. Composite action hash tamper-proofing check (Batch actions tamper-proofing) */
    char cur_hash[65] = {0};
    ai_confirmation_hash_batch_actions(actions_array, cur_hash, sizeof(cur_hash));
    if (ai_confirmation_constant_time_memcmp(tok_hash, cur_hash, 64) != 0) {
        return AI_CONFIRM_ERR_ARGS_MISMATCH;
    }

    /* 7. Anti-replay check and atomic consumption */
    return confirmation_priv_consume_nonce_atomic(tok_nonce, tok_uid, tok_exp, now);
}

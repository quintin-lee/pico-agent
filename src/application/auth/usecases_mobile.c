#include "common/pool_fwd.h"
#include "application/auth/usecases.h"
#include "common/jwt.h"
#include "domain/auth/entity.h"
#include "domain/auth/repository.h"
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
bytes_to_hex(const unsigned char* bytes, size_t len, char* out_hex)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out_hex[i * 2] = hex[(bytes[i] >> 4) & 0x0f];
        out_hex[i * 2 + 1] = hex[bytes[i] & 0x0f];
    }
    out_hex[len * 2] = '\0';
}

static int
generate_refresh_token_pair(char* out_raw, size_t raw_cap, char* out_hash, size_t hash_cap)
{
    if (!out_raw || raw_cap < 65 || !out_hash || hash_cap < 65) {
        return -1;
    }
    unsigned char rnd[32] = {0};
    if (RAND_bytes(rnd, (int)sizeof(rnd)) != 1) {
        return -1;
    }
    bytes_to_hex(rnd, sizeof(rnd), out_raw);
    OPENSSL_cleanse(rnd, sizeof(rnd));

    unsigned char digest[SHA256_DIGEST_LENGTH] = {0};
    SHA256((const unsigned char*)out_raw, strlen(out_raw), digest);
    bytes_to_hex(digest, sizeof(digest), out_hash);
    OPENSSL_cleanse(digest, sizeof(digest));
    return 0;
}

static void
hash_refresh_token(const char* raw_token, char* out_hash, size_t hash_cap)
{
    if (!raw_token || !out_hash || hash_cap < 65) {
        return;
    }
    unsigned char digest[SHA256_DIGEST_LENGTH] = {0};
    SHA256((const unsigned char*)raw_token, strlen(raw_token), digest);
    bytes_to_hex(digest, sizeof(digest), out_hash);
    OPENSSL_cleanse(digest, sizeof(digest));
}

int
auth_usecase_mobile_biometric_register(csilk_db_pool_t*                                 pool,
                                       const mobile_biometric_register_cmd_t* cmd,
                                       csilk_json_t**                        out_data,
                                       auth_usecase_result_t*                out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));

    if (!pool || !cmd || cmd->user_id <= 0 || !cmd->device_id || !cmd->device_id[0] || !out_data) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Missing device identifier");
        return -1;
    }
    if (strlen(cmd->device_id) > 120) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid device identifier length");
        return -1;
    }

    mf_user_t user = {0};
    if (mf_auth_repo_get_by_id(pool, cmd->user_id, &user) != 0) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "User not found");
        return -1;
    }
    if (user.disabled) {
        out_res->code = 1004;
        snprintf(out_res->message, sizeof(out_res->message), "Account is disabled");
        return -1;
    }

    char raw_token[65] = {0};
    char token_hash[65] = {0};
    if (generate_refresh_token_pair(raw_token, sizeof(raw_token), token_hash, sizeof(token_hash)) !=
        0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to generate device token");
        return -1;
    }

    int64_t now = (int64_t)time(NULL);
    int64_t expires_at = now + MF_MOBILE_REFRESH_TTL_SEC;
    if (mf_auth_repo_create_refresh_token(pool,
                                          user.id,
                                          cmd->device_id,
                                          cmd->device_name,
                                          token_hash,
                                          user.token_version,
                                          expires_at,
                                          now) != 0) {
        OPENSSL_cleanse(raw_token, sizeof(raw_token));
        OPENSSL_cleanse(token_hash, sizeof(token_hash));
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to save device token");
        return -1;
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "refresh_token", raw_token);
    csilk_json_add_number(resp, "refresh_expires_in", MF_MOBILE_REFRESH_TTL_SEC);
    OPENSSL_cleanse(raw_token, sizeof(raw_token));
    OPENSSL_cleanse(token_hash, sizeof(token_hash));

    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_mobile_refresh(csilk_db_pool_t*                     pool,
                            const mobile_refresh_cmd_t* cmd,
                            csilk_ctx_t*              c,
                            csilk_json_t**            out_data,
                            auth_usecase_result_t*    out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));

    if (!pool || !cmd || !cmd->device_id || !cmd->device_id[0] || !cmd->refresh_token ||
        !cmd->refresh_token[0] || !out_data) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Missing refresh credential or device identifier");
        return -1;
    }

    char old_hash[65] = {0};
    hash_refresh_token(cmd->refresh_token, old_hash, sizeof(old_hash));

    mf_refresh_token_t record = {0};
    if (mf_auth_repo_find_refresh_token_by_hash(pool, old_hash, &record) != 0) {
        OPENSSL_cleanse(old_hash, sizeof(old_hash));
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Device credential is invalid or expired; please log in with your password again");
        return -1;
    }

    if (strcmp(record.device_id, cmd->device_id) != 0) {
        OPENSSL_cleanse(old_hash, sizeof(old_hash));
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Device mismatch; please log in with your password again");
        return -1;
    }

    int64_t now = (int64_t)time(NULL);
    if (record.expires_at <= now) {
        OPENSSL_cleanse(old_hash, sizeof(old_hash));
        mf_auth_repo_revoke_refresh_token_by_device(pool, record.user_id, record.device_id, now);
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Fingerprint login credential has expired; please log in with your password again");
        return -1;
    }

    mf_user_t user = {0};
    if (mf_auth_repo_get_by_id(pool, record.user_id, &user) != 0 || user.disabled ||
        record.token_version != user.token_version) {
        OPENSSL_cleanse(old_hash, sizeof(old_hash));
        mf_auth_repo_revoke_all_refresh_tokens(pool, record.user_id, now);
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Account session has expired; please log in with your password again");
        return -1;
    }

    char new_raw[65] = {0};
    char new_hash[65] = {0};
    if (generate_refresh_token_pair(new_raw, sizeof(new_raw), new_hash, sizeof(new_hash)) != 0) {
        OPENSSL_cleanse(old_hash, sizeof(old_hash));
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to generate new device token");
        return -1;
    }

    int64_t new_expires_at = now + MF_MOBILE_REFRESH_TTL_SEC;
    int     rot_rc = mf_auth_repo_rotate_refresh_token(
        pool, record.id, old_hash, new_hash, new_expires_at, now);
    OPENSSL_cleanse(old_hash, sizeof(old_hash));
    OPENSSL_cleanse(new_hash, sizeof(new_hash));

    if (rot_rc != 0) {
        OPENSSL_cleanse(new_raw, sizeof(new_raw));
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Device credential already used or invalid; please log in again");
        return -1;
    }

    char* jwt = jwt_generate_token_with_ttl(
        c, user.id, (int)user.token_version, MF_JWT_DEFAULT_TTL_SEC);
    if (!jwt) {
        OPENSSL_cleanse(new_raw, sizeof(new_raw));
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to issue access token");
        return -1;
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "token", jwt);
    csilk_json_add_number(resp, "expires_in", MF_JWT_DEFAULT_TTL_SEC);
    csilk_json_add_string(resp, "refresh_token", new_raw);
    csilk_json_add_number(resp, "refresh_expires_in", MF_MOBILE_REFRESH_TTL_SEC);
    free(jwt);
    OPENSSL_cleanse(new_raw, sizeof(new_raw));

    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_mobile_biometric_revoke(csilk_db_pool_t*                               pool,
                                     const mobile_biometric_revoke_cmd_t* cmd,
                                     auth_usecase_result_t*              out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));

    if (!pool || !cmd || cmd->user_id <= 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid parameter");
        return -1;
    }

    int64_t now = (int64_t)time(NULL);
    int     rc;
    if (cmd->device_id && cmd->device_id[0]) {
        rc = mf_auth_repo_revoke_refresh_token_by_device(pool, cmd->user_id, cmd->device_id, now);
    } else {
        rc = mf_auth_repo_revoke_all_refresh_tokens(pool, cmd->user_id, now);
    }
    if (rc != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to revoke device credential");
        return -1;
    }

    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

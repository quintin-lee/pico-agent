/**
 * @file usecases_device.c
 * @brief Cross-device (Web / Tauri desktop) login session sharing use cases
 *
 * One-time tickets are used for 'Web logged in -> passwordless desktop entry'; device-bound refresh tokens
 * let both clients renew after the 24h JWT expires and support revoking individual devices.
 */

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

#define MF_DEVICE_TICKET_TTL_SEC 60
#define MF_DEVICE_SESSION_LIST_CAP 100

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

/** Generate a 64-character hex random string and its sha256(hex), used as the plaintext token and the stored DB hash respectively */
static int
generate_token_pair(char* out_raw, size_t raw_cap, char* out_hash, size_t hash_cap)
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
hash_token(const char* raw_token, char* out_hash, size_t hash_cap)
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
auth_usecase_issue_refresh_token(csilk_db_pool_t* pool,
                                 int64_t          user_id,
                                 const char*      device_id,
                                 const char*      device_name,
                                 int64_t          token_version,
                                 csilk_json_t*    out_data)
{
    if (!pool || user_id <= 0 || !out_data || !device_id || !device_id[0]) {
        return -1;
    }

    char raw[65] = {0};
    char hash[65] = {0};
    if (generate_token_pair(raw, sizeof(raw), hash, sizeof(hash)) != 0) {
        return -1;
    }

    int64_t now = (int64_t)time(NULL);
    int64_t expires_at = now + MF_MOBILE_REFRESH_TTL_SEC;
    if (mf_auth_repo_create_refresh_token(pool,
                                          user_id,
                                          device_id,
                                          device_name ? device_name : "",
                                          hash,
                                          token_version,
                                          expires_at,
                                          now) != 0) {
        OPENSSL_cleanse(raw, sizeof(raw));
        return -1;
    }

    mf_refresh_token_t record = {0};
    if (mf_auth_repo_find_refresh_token_by_hash(pool, hash, &record) != 0) {
        OPENSSL_cleanse(raw, sizeof(raw));
        return -1;
    }

    csilk_json_add_string(out_data, "refresh_token", raw);
    csilk_json_add_number(out_data, "refresh_expires_in", MF_MOBILE_REFRESH_TTL_SEC);
    csilk_json_add_number(out_data, "device_session_id", (double)record.id);
    OPENSSL_cleanse(raw, sizeof(raw));
    return 0;
}

int
auth_usecase_device_ticket_create(csilk_db_pool_t*       pool,
                                  int64_t                user_id,
                                  csilk_json_t**         out_data,
                                  auth_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));

    if (!pool || user_id <= 0 || !out_data) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Login required");
        return -1;
    }

    mf_user_t user = {0};
    if (mf_auth_repo_get_by_id(pool, user_id, &user) != 0) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "User not found");
        return -1;
    }

    char raw[65] = {0};
    char hash[65] = {0};
    if (generate_token_pair(raw, sizeof(raw), hash, sizeof(hash)) != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to generate login ticket");
        return -1;
    }

    int64_t now = (int64_t)time(NULL);
    if (mf_auth_repo_create_device_ticket(
            pool, user_id, hash, user.token_version, now + MF_DEVICE_TICKET_TTL_SEC, now) != 0) {
        OPENSSL_cleanse(raw, sizeof(raw));
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to save login ticket");
        return -1;
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "ticket", raw);
    csilk_json_add_number(resp, "expires_in", MF_DEVICE_TICKET_TTL_SEC);
    *out_data = resp;
    OPENSSL_cleanse(raw, sizeof(raw));
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_device_ticket_exchange(csilk_db_pool_t*                       pool,
                                    const device_ticket_exchange_cmd_t* cmd,
                                    csilk_ctx_t*                        c,
                                    csilk_json_t**                      out_data,
                                    auth_usecase_result_t*              out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));

    if (!pool || !cmd || !cmd->ticket || !cmd->ticket[0] || !cmd->device_id || !cmd->device_id[0] ||
        !out_data) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Missing ticket or device identifier");
        return -1;
    }

    char hash[65] = {0};
    hash_token(cmd->ticket, hash, sizeof(hash));

    int64_t now = (int64_t)time(NULL);
    int64_t ticket_user = 0;
    int64_t ticket_version = -1;
    if (mf_auth_repo_consume_device_ticket(pool, hash, now, &ticket_user, &ticket_version) != 0 ||
        ticket_user <= 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Ticket is invalid, already used or expired");
        return -1;
    }

    mf_user_t user = {0};
    if (mf_auth_repo_get_by_id(pool, ticket_user, &user) != 0 || user.disabled ||
        user.token_version != ticket_version) {
        /* token_version has changed after global logout / password change; unconsumed tickets must be invalidated */
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Login has expired; please log in again");
        return -1;
    }

    char* token = jwt_generate_token(c, user.id, (int)user.token_version);
    if (!token) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to issue tokens");
        return -1;
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "token", token);
    csilk_json_add_number(resp, "expires_in", MF_JWT_DEFAULT_TTL_SEC);
    free(token);

    char device_name[160] = {0};
    if (cmd->device_name && cmd->device_name[0]) {
        snprintf(device_name, sizeof(device_name), "%s", cmd->device_name);
    } else if (cmd->platform && cmd->platform[0]) {
        snprintf(device_name, sizeof(device_name), "%s", cmd->platform);
    } else {
        snprintf(device_name, sizeof(device_name), "Desktop");
    }

    if (auth_usecase_issue_refresh_token(
            pool, user.id, cmd->device_id, device_name, user.token_version, resp) != 0) {
        csilk_json_free(resp);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to issue refresh token");
        return -1;
    }

    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_refresh(csilk_db_pool_t*             pool,
                     const mobile_refresh_cmd_t* cmd,
                     csilk_ctx_t*                c,
                     csilk_json_t**              out_data,
                     auth_usecase_result_t*      out_res)
{
    return auth_usecase_mobile_refresh(pool, cmd, c, out_data, out_res);
}

int
auth_usecase_devices_list(csilk_db_pool_t*       pool,
                          int64_t                user_id,
                          csilk_json_t**         out_data,
                          auth_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));

    if (!pool || user_id <= 0 || !out_data) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Login required");
        return -1;
    }

    mf_device_session_t items[MF_DEVICE_SESSION_LIST_CAP];
    size_t              count = 0;
    if (mf_auth_repo_list_device_sessions(
            pool, user_id, (int64_t)time(NULL), items, MF_DEVICE_SESSION_LIST_CAP, &count) != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to query device sessions");
        return -1;
    }

    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < count; i++) {
        csilk_json_t* item = csilk_json_object();
        csilk_json_add_number(item, "id", (double)items[i].id);
        csilk_json_add_string(item, "device_id", items[i].device_id);
        csilk_json_add_string(item, "device_name", items[i].device_name);
        csilk_json_add_number(item, "last_used_at", (double)items[i].last_used_at);
        csilk_json_add_number(item, "created_at", (double)items[i].created_at);
        csilk_json_array_append(arr, item);
    }
    *out_data = arr;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_device_revoke(csilk_db_pool_t*             pool,
                           const device_revoke_cmd_t* cmd,
                           auth_usecase_result_t*     out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));

    if (!pool || !cmd || cmd->user_id <= 0 || cmd->device_session_id <= 0) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Missing device session identifier");
        return -1;
    }

    int rc = mf_auth_repo_revoke_refresh_token_by_id(
        pool, cmd->user_id, cmd->device_session_id, (int64_t)time(NULL));
    if (rc != 0) {
        out_res->code = (rc == -2) ? 1003 : 500;
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "%s",
                 rc == -2 ? "Device session not found or revoked" : "Failed to revoke device session");
        return -1;
    }

    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

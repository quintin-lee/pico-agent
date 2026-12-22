#include "infrastructure/repositories/auth_repo_impl.h"
#include "common/db.h"
#include <openssl/crypto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
purge_expired_oauth_states(csilk_db_pool_t* db_pool, int64_t now_ts)
{
    csilk_json_t* del_res = csilk_db_query_param_json_typed(
        db_pool,
        "DELETE FROM oauth_auth_states WHERE expires_at < ?",
        (const csilk_db_param_t[]){db_param_i64(now_ts), csilk_db_params_end()});
    if (del_res) {
        csilk_json_free(del_res);
    }
}

int
mf_auth_repo_oauth_state_create(csilk_db_pool_t* pool,
                                const char*      state,
                                const char*      provider,
                                const char*      code_verifier,
                                const char*      nonce,
                                int64_t          expires_at,
                                int64_t          now_ts)
{
    if (!pool || !state || !state[0] || !provider || !provider[0] || !code_verifier ||
        !code_verifier[0]) {
        return -1;
    }

    csilk_db_pool_t* db_pool = pool;
    purge_expired_oauth_states(db_pool, now_ts);

    const char* safe_nonce = nonce ? nonce : "";

    csilk_json_t* res = csilk_db_query_param_json_typed(
        db_pool,
        "INSERT INTO oauth_auth_states "
        "(state, provider, code_verifier, nonce, expires_at, created_at) "
        "VALUES (?, ?, ?, ?, ?, ?) RETURNING state",
        (const csilk_db_param_t[]){db_param_text(state),
                                   db_param_text(provider),
                                   db_param_text(code_verifier),
                                   db_param_text(safe_nonce),
                                   db_param_i64(expires_at),
                                   db_param_i64(now_ts),
                                   csilk_db_params_end()});
    if (!res) {
        return -1;
    }
    int rc = (csilk_json_array_size(res) > 0) ? 0 : -1;
    csilk_json_free(res);
    return rc;
}

int
mf_auth_repo_oauth_state_consume(csilk_db_pool_t*  pool,
                                 const char*       state,
                                 const char*       provider,
                                 int64_t           now_ts,
                                 mf_oauth_state_t* out_state)
{
    if (!pool || !state || !state[0] || !provider || !provider[0]) {
        return -1;
    }

    mf_oauth_state_t  local_state = {0};
    mf_oauth_state_t* dst = out_state ? out_state : &local_state;
    memset(dst, 0, sizeof(*dst));

    csilk_db_pool_t* db_pool = pool;
    csilk_json_t*    res = csilk_db_query_param_json(
        db_pool,
        "DELETE FROM oauth_auth_states WHERE state = ? AND provider = ? "
           "RETURNING state, provider, code_verifier, nonce, expires_at, created_at",
        (const char*[]){state, provider, NULL});
    if (!res) {
        return -1;
    }
    if (csilk_json_array_size(res) == 0) {
        csilk_json_free(res);
        purge_expired_oauth_states(db_pool, now_ts);
        return -1;
    }

    const csilk_json_t* row = csilk_json_array_get(res, 0);
    const char*         s = csilk_json_get_string(row, "state");
    if (s) {
        snprintf(dst->state, sizeof(dst->state), "%s", s);
    }
    s = csilk_json_get_string(row, "provider");
    if (s) {
        snprintf(dst->provider, sizeof(dst->provider), "%s", s);
    }
    s = csilk_json_get_string(row, "code_verifier");
    if (s) {
        snprintf(dst->code_verifier, sizeof(dst->code_verifier), "%s", s);
    }
    s = csilk_json_get_string(row, "nonce");
    if (s) {
        snprintf(dst->nonce, sizeof(dst->nonce), "%s", s);
    }
    dst->expires_at = db_get_int(row, "expires_at");
    dst->created_at = db_get_int(row, "created_at");
    csilk_json_free(res);

    purge_expired_oauth_states(db_pool, now_ts);

    if (dst->expires_at < now_ts) {
        OPENSSL_cleanse(dst, sizeof(*dst));
        return -2;
    }
    if (!out_state) {
        OPENSSL_cleanse(&local_state, sizeof(local_state));
    }
    return 0;
}

int
mf_auth_repo_totp_consume_step(
    csilk_db_pool_t* pool, int64_t user_id, int64_t time_step, int64_t expires_at, int64_t now_ts)
{
    if (!pool || user_id <= 0 || time_step < 0) {
        return -1;
    }

    csilk_db_pool_t* db_pool = pool;
    csilk_json_t*    del_res = csilk_db_query_param_json_typed(
        db_pool,
        "DELETE FROM totp_used_steps WHERE expires_at < ?",
        (const csilk_db_param_t[]){db_param_i64(now_ts), csilk_db_params_end()});
    if (del_res) {
        csilk_json_free(del_res);
    }

    csilk_json_t* res = csilk_db_query_param_json_typed(
        db_pool,
        "INSERT INTO totp_used_steps (user_id, time_step, expires_at, used_at) "
        "VALUES (?, ?, ?, ?) ON CONFLICT (user_id, time_step) DO NOTHING RETURNING time_step",
        (const csilk_db_param_t[]){db_param_i64(user_id),
                                   db_param_i64(time_step),
                                   db_param_i64(expires_at),
                                   db_param_i64(now_ts),
                                   csilk_db_params_end()});
    if (!res) {
        return -1;
    }
    int rc = (csilk_json_array_size(res) > 0) ? 0 : 1;
    csilk_json_free(res);
    return rc;
}

int
mf_auth_repo_totp_clear_user_steps(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return -1;
    }

    csilk_json_t* res = csilk_db_query_param_json_typed(
        pool,
        "DELETE FROM totp_used_steps WHERE user_id = ?",
        (const csilk_db_param_t[]){db_param_i64(user_id), csilk_db_params_end()});
    if (!res) {
        return -1;
    }
    csilk_json_free(res);
    return 0;
}

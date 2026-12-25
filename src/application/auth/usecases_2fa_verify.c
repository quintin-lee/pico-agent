#include "application/auth/auth_internal.h"
#include "application/auth/usecases_2fa_priv.h"

/* Normalize two-factor authentication codes (extract clean lowercase character set and pure digit stream):
   handles fullwidth digits (０-９), fullwidth Latin letters (ａ-ｚ/Ａ-Ｚ), various dashes (—, –, −, －),
   zero-width characters (\u200B-\u200D), BOM (\uFEFF), fullwidth space and non-breaking space. */
size_t
usecases_2fa_priv_normalize_code(const char* in, char* out_clean, char* out_digits, size_t cap)
{
    if (!in || !out_clean || cap == 0) {
        if (out_clean && cap > 0) {
            out_clean[0] = '\0';
        }
        if (out_digits && cap > 0) {
            out_digits[0] = '\0';
        }
        return 0;
    }
    size_t               clean_len = 0;
    size_t               digits_len = 0;
    const unsigned char* p = (const unsigned char*)in;

    while (*p && clean_len + 1 < cap) {
        /* 1. UTF-8 3-byte sequences */
        if (p[0] == 0xEF && p[1] == 0xBC && p[2] >= 0x90 && p[2] <= 0x99) {
            /* Fullwidth digits ０-９ -> '0'-'9' */
            char d = (char)('0' + (p[2] - 0x90));
            out_clean[clean_len++] = d;
            if (out_digits && digits_len + 1 < cap) {
                out_digits[digits_len++] = d;
            }
            p += 3;
            continue;
        }
        if (p[0] == 0xEF && p[1] == 0xBC && p[2] >= 0xA1 && p[2] <= 0xBA) {
            /* Fullwidth uppercase Ａ-Ｚ -> 'A'-'Z' */
            char ch = (char)('A' + (p[2] - 0xA1));
            out_clean[clean_len++] = ch;
            p += 3;
            continue;
        }
        if (p[0] == 0xEF && p[1] == 0xBD && p[2] >= 0x81 && p[2] <= 0x9A) {
            /* Fullwidth lowercase ａ-ｚ -> 'a'-'z' */
            char ch = (char)('a' + (p[2] - 0x81));
            out_clean[clean_len++] = ch;
            p += 3;
            continue;
        }
        if ((p[0] == 0xEF && p[1] == 0xBC && p[2] == 0x8D) ||
            (p[0] == 0xE2 && p[1] == 0x80 && (p[2] == 0x94 || p[2] == 0x93)) ||
            (p[0] == 0xE2 && p[1] == 0x88 && p[2] == 0x92)) {
            /* Fullwidth/long/short dashes/minus －, —, –, − -> '-' */
            out_clean[clean_len++] = '-';
            p += 3;
            continue;
        }
        if ((p[0] == 0xE2 && p[1] == 0x80 && (p[2] >= 0x8B && p[2] <= 0x8D)) ||
            (p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) ||
            (p[0] == 0xE3 && p[1] == 0x80 && p[2] == 0x80)) {
            /* Zero-width space / BOM / fullwidth space -> ignored */
            p += 3;
            continue;
        }
        /* 2. UTF-8 2-byte sequences */
        if (p[0] == 0xC2 && p[1] == 0xA0) {
            /* Non-breaking space \u00A0 -> ignored */
            p += 2;
            continue;
        }
        /* 3. ASCII characters */
        unsigned char ch = *p++;
        if (ch <= ' ' || ch == 127) {
            continue;
        }
        if (ch >= '0' && ch <= '9') {
            out_clean[clean_len++] = (char)ch;
            if (out_digits && digits_len + 1 < cap) {
                out_digits[digits_len++] = (char)ch;
            }
        } else if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) {
            out_clean[clean_len++] = (char)ch;
        } else if (ch == '-') {
            out_clean[clean_len++] = '-';
        }
    }
    out_clean[clean_len] = '\0';
    if (out_digits) {
        out_digits[digits_len] = '\0';
    }
    return clean_len;
}

/* Configurable maximum TOTP clock skew window: default ±2 steps (±60s), adjustable within [1, 10] via PICO_AGENT_TOTP_WINDOW_STEPS. */
static int
mf_totp_window_steps(void)
{
    char        buf[32] = {0};
    const char* raw = config_env_get("PICO_AGENT_TOTP_WINDOW_STEPS", buf, sizeof(buf), NULL);
    if (!raw || !raw[0]) {
        return 2;
    }
    char* end = NULL;
    long  v = strtol(raw, &end, 10);
    if (!end || *end != '\0' || v < 1) {
        return 2;
    }
    if (v > 10) {
        return 10;
    }
    return (int)v;
}

/* Atomic replay prevention via the database unique constraint (user_id, time_step), plus cleanup of expired windows. */
bool
usecases_2fa_priv_replay_consume_db(csilk_db_pool_t* pool, int64_t user_id, int64_t matched_step)
{
    if (!pool || user_id <= 0 || matched_step < 0) {
        return false;
    }
    int64_t now_ts = (int64_t)time(NULL);
    /* Covers the maximum configurable ±10 steps (300s) plus boundary margin (12 steps = 360s total) */
    int64_t expires_at = (matched_step + 12LL) * 30LL;
    return mf_auth_repo_totp_consume_step(pool, user_id, matched_step, expires_at, now_ts) == 0;
}

void
mf_auth_totp_replay_clear_user(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return;
    }
    mf_auth_repo_totp_clear_user_steps(pool, user_id);
}

/* TOTP verification wrapper: iterate over the configured step window (default ±2 steps = ±60s, adjustable via PICO_AGENT_TOTP_WINDOW_STEPS)
   and compare in constant time with CRYPTO_memcmp to avoid leaking the matching time step via early return. */
bool
usecases_2fa_priv_verify_lenient(const char* base32_secret,
                                 const char* code,
                                 uint64_t*   out_server_ts,
                                 int64_t*    out_matched_step)
{
    uint64_t now = (uint64_t)time(NULL);
    if (out_server_ts) {
        *out_server_ts = now;
    }
    if (out_matched_step) {
        *out_matched_step = 0;
    }
    if (!base32_secret || !base32_secret[0] || !code) {
        return false;
    }
    char clean[32] = {0};
    char digits[32] = {0};
    usecases_2fa_priv_normalize_code(code, clean, digits, sizeof(clean));
    size_t dlen = strlen(digits);
    OPENSSL_cleanse(clean, sizeof(clean));
    if (dlen != 6U) {
        OPENSSL_cleanse(digits, sizeof(digits));
        return false;
    }
    int     window = mf_totp_window_steps();
    int64_t base_step = (int64_t)(now / 30ULL);
    bool    matched = false;
    int64_t best_step = 0;
    for (int step = -window; step <= window; step++) {
        int64_t cand_step = base_step + step;
        if (cand_step < 0) {
            continue;
        }
        uint64_t t = (uint64_t)cand_step * 30ULL;
        char     expected[8] = {0};
        if (mf_totp_generate_code(base32_secret, t, expected, sizeof(expected)) == 0 &&
            strlen(expected) == 6U && CRYPTO_memcmp(expected, digits, 6U) == 0 && !matched) {
            matched = true;
            best_step = cand_step;
        }
        OPENSSL_cleanse(expected, sizeof(expected));
    }
    OPENSSL_cleanse(digits, sizeof(digits));
    if (matched && out_matched_step) {
        *out_matched_step = best_step;
    }
    return matched;
}

int
auth_usecase_2fa_verify_login(csilk_db_pool_t*              pool,
                              const verify_2fa_login_cmd_t* cmd,
                              csilk_json_t**                out_data,
                              auth_usecase_result_t*        out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !cmd || !cmd->temp_token || !cmd->code || !cmd->code[0]) {
        out_res->code = 1002;
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "Missing temp_token or verification code");
        return -1;
    }

    const char* secret_jwt = config_secret_get("JWT_SECRET", NULL, 0);
    if (!secret_jwt) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "JWT secret is not configured");
        return -1;
    }

    csilk_jwt_options_t jwt_opts = {
        .algorithm = CSILK_JWT_HS256,
        .flags = CSILK_JWT_REQUIRE_EXP,
        .leeway_sec = 0,
    };
    csilk_json_t* payload =
        csilk_jwt_verify_options(NULL, cmd->temp_token, secret_jwt, strlen(secret_jwt), &jwt_opts);
    if (!payload) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Unauthorized");
        return -1;
    }

    const char* token_type = csilk_json_get_string(payload, "type");
    if (!token_type || strcmp(token_type, "2fa_pending") != 0) {
        csilk_json_free(payload);
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid 2FA temporary credential");
        return -1;
    }

    int64_t user_id = db_get_int(payload, "sub");
    int     token_v = (int)db_get_int(payload, "v");
    csilk_json_free(payload);
    if (user_id <= 0) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Unauthorized");
        return -1;
    }

    mf_user_t user = {0};
    if (mf_auth_repo_get_by_id(pool, user_id, &user) != 0 || user.token_version != token_v ||
        user.disabled) {
        out_res->code = 1001;
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "Unauthorized or temporary credential has expired");
        return -1;
    }

    /* Normalize input: extract clean lowercase clean_code and pure digit string digits_code */
    char clean_code[32] = {0};
    char digits_code[32] = {0};
    usecases_2fa_priv_normalize_code(cmd->code, clean_code, digits_code, sizeof(clean_code));

    bool     ok = false;
    uint64_t server_ts = (uint64_t)time(NULL);
    int64_t  matched_step = 0;

    /* 1. If a 6-digit number is extracted, verify it as a TOTP code first (configurable step tolerance + atomic DB step replay prevention) */
    if (strlen(digits_code) == 6 && user.totp_secret[0]) {
        char plain_secret[128] = {0};
        if (mf_totp_secret_decrypt(user.id, user.totp_secret, plain_secret, sizeof(plain_secret)) ==
            0) {
            if (usecases_2fa_priv_verify_lenient(
                    plain_secret, digits_code, &server_ts, &matched_step) &&
                usecases_2fa_priv_replay_consume_db(pool, user.id, matched_step)) {
                ok = true;
            }
        }
        OPENSSL_cleanse(plain_secret, sizeof(plain_secret));
    }
    if (!ok && user.totp_backup_codes[0] != '\0') {
        char updated_codes[1024];
        /* 2. Match backup codes in order: original case, all lowercase, all uppercase, and variants with/without '-' */
        char clean_lower[32] = {0};
        char clean_upper[32] = {0};
        for (size_t i = 0; clean_code[i] && i < sizeof(clean_lower) - 1; i++) {
            char ch = clean_code[i];
            clean_lower[i] = (char)((ch >= 'A' && ch <= 'Z') ? (ch + ('a' - 'A')) : ch);
            clean_upper[i] = (char)((ch >= 'a' && ch <= 'z') ? (ch - ('a' - 'A')) : ch);
        }

        const char* try_codes[6];
        int         try_count = 0;
        try_codes[try_count++] = clean_code;
        if (strcmp(clean_lower, clean_code) != 0) {
            try_codes[try_count++] = clean_lower;
        }
        if (strcmp(clean_upper, clean_code) != 0) {
            try_codes[try_count++] = clean_upper;
        }

        char   alt_code[32] = {0};
        size_t clen = strlen(clean_code);
        if (clen == 9 && clean_code[4] == '-') {
            memcpy(alt_code, clean_code, 4);
            memcpy(alt_code + 4, clean_code + 5, 4);
            alt_code[8] = '\0';
        } else if (clen == 8) {
            memcpy(alt_code, clean_code, 4);
            alt_code[4] = '-';
            memcpy(alt_code + 5, clean_code + 4, 4);
            alt_code[9] = '\0';
        }
        char alt_lower[32] = {0};
        char alt_upper[32] = {0};
        if (alt_code[0]) {
            for (size_t i = 0; alt_code[i] && i < sizeof(alt_lower) - 1; i++) {
                char ch = alt_code[i];
                alt_lower[i] = (char)((ch >= 'A' && ch <= 'Z') ? (ch + ('a' - 'A')) : ch);
                alt_upper[i] = (char)((ch >= 'a' && ch <= 'z') ? (ch - ('a' - 'A')) : ch);
            }
            try_codes[try_count++] = alt_code;
            if (strcmp(alt_lower, alt_code) != 0) {
                try_codes[try_count++] = alt_lower;
            }
            if (strcmp(alt_upper, alt_code) != 0) {
                try_codes[try_count++] = alt_upper;
            }
        }

        for (int i = 0; i < try_count; i++) {
            if (mf_totp_verify_and_consume_backup_code(
                    user.totp_backup_codes, try_codes[i], updated_codes, sizeof(updated_codes))) {
                db_tx_scope_t cas_scope;
                if (db_tx_scope_begin(pool, "mf_2fa_backup_cas", &cas_scope) == 0) {
                    int cas_rc = mf_auth_repo_cas_backup_codes(
                        pool, user_id, user.totp_backup_codes, updated_codes);
                    if (cas_rc == 0 && db_tx_scope_commit(pool, &cas_scope) == 0) {
                        ok = true;
                    } else {
                        db_tx_scope_rollback(pool, &cas_scope);
                    }
                }
                break;
            }
        }
    }

    if (!ok) {
        out_res->code = 1002;
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 "Incorrect dynamic code or backup code already used (server time "
                 "%llu). If failures persist, calibrate your phone/computer clock to UTC and retry",
                 (unsigned long long)server_ts);
        /* Attach the server timestamp to data for frontend diagnostics */
        csilk_json_t* diag = csilk_json_object();
        csilk_json_add_number(diag, "server_unix_ts", (double)server_ts);
        csilk_json_add_string(diag,
                              "hint",
                              "Server clock and local clock may differ by more than 60s; calibrate "
                              "NTP and retry");
        *out_data = diag;
        return -1;
    }

    char*         token = jwt_generate_token(NULL, user_id, user.token_version);
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "token", token ? token : "");
    csilk_json_add_number(resp, "expires_in", 86400);
    if (token) {
        free(token);
    }
    if (cmd->device_id && cmd->device_id[0]) {
        (void)auth_usecase_issue_refresh_token(
            pool, user_id, cmd->device_id, cmd->device_name, user.token_version, resp);
    }

    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

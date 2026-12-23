#pragma once

void
ai_confirmation_set_secret(const char* secret)
{
    pthread_mutex_lock(&s_nonce_lock);
    if (secret && secret[0]) {
        strncpy(s_custom_secret, secret, sizeof(s_custom_secret) - 1);
        s_has_custom_secret = true;
    } else {
        s_custom_secret[0] = '\0';
        s_has_custom_secret = false;
    }
    pthread_mutex_unlock(&s_nonce_lock);
}

void
ai_confirmation_reset_nonce_cache(void)
{
    pthread_mutex_lock(&s_nonce_lock);
    s_nonce_count = 0;
    s_nonce_ring = 0;
    memset(s_consumed_nonces, 0, sizeof(s_consumed_nonces));
    pthread_mutex_unlock(&s_nonce_lock);
}

const char*
ai_confirmation_get_secret(void)
{
    static _Thread_local char tls_secret[256];
    static char               s_derived_key[65] = {0};
    static char               s_derived_src[256] = {0};
    static pthread_mutex_t    s_derived_lock = PTHREAD_MUTEX_INITIALIZER;

    pthread_mutex_lock(&s_nonce_lock);
    if (s_has_custom_secret && s_custom_secret[0]) {
        snprintf(tls_secret, sizeof(tls_secret), "%s", s_custom_secret);
        pthread_mutex_unlock(&s_nonce_lock);
        return tls_secret;
    }
    pthread_mutex_unlock(&s_nonce_lock);

    const char* sec_ai = config_secret_get("AI_SECRET", NULL, 0);
    if (sec_ai && sec_ai[0]) {
        return sec_ai;
    }

    const char* sec_jwt = config_secret_get("JWT_SECRET", NULL, 0);
    if (sec_jwt && sec_jwt[0]) {
        /* Domain-separated key derivation: when AI_SECRET is not explicitly configured, derive an independent subkey via
         * HMAC-SHA256(JWT_SECRET, domain), preserving zero-config self-hosting convenience while avoiding direct reuse
         * of the same signing key as HS256 JWT. */
        static const unsigned char k_domain[] = "pico-agent-ai-confirmation-v1";
        pthread_mutex_lock(&s_derived_lock);
        if (strcmp(s_derived_src, sec_jwt) != 0 || s_derived_key[0] == '\0') {
            unsigned char mac[EVP_MAX_MD_SIZE];
            unsigned int  mac_len = 0;
            if (HMAC(EVP_sha256(),
                     sec_jwt,
                     (int)strlen(sec_jwt),
                     k_domain,
                     sizeof(k_domain) - 1,
                     mac,
                     &mac_len) &&
                mac_len == 32) {
                for (unsigned int i = 0; i < mac_len; i++) {
                    snprintf(s_derived_key + (i * 2), 3, "%02x", mac[i]);
                }
                s_derived_key[64] = '\0';
                snprintf(s_derived_src, sizeof(s_derived_src), "%s", sec_jwt);
            }
            OPENSSL_cleanse(mac, sizeof(mac));
        }
        snprintf(tls_secret, sizeof(tls_secret), "%s", s_derived_key);
        pthread_mutex_unlock(&s_derived_lock);
        if (tls_secret[0]) {
            return tls_secret;
        }
    }

    char cfg_secret[128] = {0};
    if (config_get_str("config/ai.json", "secret", cfg_secret, sizeof(cfg_secret)) == 0 &&
        cfg_secret[0]) {
        snprintf(tls_secret, sizeof(tls_secret), "%s", cfg_secret);
        return tls_secret;
    }

    if (config_secret_is_test_mode()) {
        return "test_env_ai_confirmation_fallback_key";
    }

    return NULL;
}

int
ai_confirmation_constant_time_memcmp(const void* a, const void* b, size_t len)
{
    if (!a || !b) {
        return 1;
    }
    const unsigned char* ua = (const unsigned char*)a;
    const unsigned char* ub = (const unsigned char*)b;
    unsigned char        diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= (ua[i] ^ ub[i]);
    }
    return diff != 0;
}

static bool
compute_hmac_hex(const char* data, const char* secret, char* out_hex, size_t out_sz)
{
    if (!data || !secret || !secret[0] || !out_hex || out_sz < SHA256_DIGEST_LENGTH * 2 + 1) {
        if (out_hex && out_sz > 0) {
            out_hex[0] = '\0';
        }
        return false;
    }
    unsigned char md[SHA256_DIGEST_LENGTH];
    unsigned int  mdlen = 0;
    if (!HMAC(EVP_sha256(),
              secret,
              (int)strlen(secret),
              (const unsigned char*)data,
              strlen(data),
              md,
              &mdlen) ||
        mdlen != SHA256_DIGEST_LENGTH) {
        out_hex[0] = '\0';
        return false;
    }
    static const char* hex = "0123456789abcdef";
    for (size_t i = 0; i < SHA256_DIGEST_LENGTH; i++) {
        out_hex[i * 2] = hex[md[i] >> 4];
        out_hex[i * 2 + 1] = hex[md[i] & 0xf];
    }
    out_hex[SHA256_DIGEST_LENGTH * 2] = '\0';
    return true;
}

static int
cmp_keys(const void* a, const void* b)
{
    return strcmp(*(const char**)a, *(const char**)b);
}

void
ai_confirmation_hash_args(const csilk_json_t* args, char* out_hash, size_t out_hash_sz)
{
    if (!out_hash || out_hash_sz < 65) {
        return;
    }
    if (!args) {
        strncpy(out_hash,
                "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                out_hash_sz - 1);
        out_hash[64] = '\0';
        return;
    }

    /* Construct a clean arguments object with keys sorted alphabetically (Canonical JSON Hashing) */
    csilk_json_t* clean = csilk_json_object();
    if (csilk_json_is_object(args)) {
        size_t sz = csilk_json_object_size(args);
        if (sz > 0) {
            const char** keys = (const char**)malloc(sizeof(const char*) * sz);
            if (!keys) {
                csilk_json_free(clean);
                strncpy(out_hash,
                        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                        out_hash_sz - 1);
                out_hash[64] = '\0';
                return;
            }
            size_t valid_cnt = 0;
            for (size_t i = 0; i < sz; i++) {
                const char* k = csilk_json_object_key(args, i);
                if (!k || strcmp(k, "draft_token") == 0 || strcmp(k, "token") == 0) {
                    continue;
                }
                keys[valid_cnt++] = k;
            }
            if (valid_cnt > 1) {
                qsort(keys, valid_cnt, sizeof(const char*), cmp_keys);
            }
            for (size_t i = 0; i < valid_cnt; i++) {
                const char*   k = keys[i];
                csilk_json_t* v = csilk_json_get(args, k);
                if (!v) {
                    continue;
                }
                if (csilk_json_is_string(v)) {
                    csilk_json_add_string(clean, k, csilk_json_string_value(v));
                } else if (csilk_json_is_number(v)) {
                    csilk_json_add_number(clean, k, csilk_json_number_value(v));
                } else if (csilk_json_is_bool(v)) {
                    csilk_json_add_bool(clean, k, csilk_json_bool_value(v));
                } else if (csilk_json_is_null(v)) {
                    csilk_json_add_null(clean, k);
                } else if (csilk_json_is_object(v)) {
                    csilk_json_add_object(clean, k, csilk_json_copy(v));
                } else if (csilk_json_is_array(v)) {
                    csilk_json_add_array(clean, k, csilk_json_copy(v));
                }
            }
            free(keys);
        }
    }

    size_t len = 0;
    char*  serialized = csilk_json_serialize(clean, &len);
    csilk_json_free(clean);

    if (!serialized) {
        strncpy(out_hash,
                "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                out_hash_sz - 1);
        out_hash[64] = '\0';
        return;
    }

    unsigned char md[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char*)serialized, len, md);
    free(serialized);

    static const char* hex = "0123456789abcdef";
    for (size_t i = 0; i < SHA256_DIGEST_LENGTH; i++) {
        out_hash[i * 2] = hex[md[i] >> 4];
        out_hash[i * 2 + 1] = hex[md[i] & 0xf];
    }
    out_hash[64] = '\0';
}

static bool
is_nonce_consumed_locked(const char* nonce, int64_t now)
{
    for (size_t i = 0; i < s_nonce_count; i++) {
        if (s_consumed_nonces[i].expiration >= now &&
            strcmp(s_consumed_nonces[i].nonce, nonce) == 0) {
            return true;
        }
    }
    return false;
}

static void
record_nonce_consumed_locked(const char* nonce, int64_t expiration)
{
    int64_t now = (int64_t)time(NULL);
    /* Look for an expired slot to reuse */
    for (size_t i = 0; i < s_nonce_count; i++) {
        if (s_consumed_nonces[i].expiration < now) {
            snprintf(s_consumed_nonces[i].nonce, sizeof(s_consumed_nonces[i].nonce), "%s", nonce);
            s_consumed_nonces[i].expiration = expiration;
            return;
        }
    }
    if (s_nonce_count < MAX_NONCES) {
        snprintf(s_consumed_nonces[s_nonce_count].nonce,
                 sizeof(s_consumed_nonces[s_nonce_count].nonce),
                 "%s",
                 nonce);
        s_consumed_nonces[s_nonce_count].expiration = expiration;
        s_nonce_count++;
    } else {
        /* Ring overwrite: rotate by cursor (called under s_nonce_lock in this function), deterministic and independent of the global PRNG */
        size_t idx = s_nonce_ring;
        s_nonce_ring = (s_nonce_ring + 1) % MAX_NONCES;
        snprintf(s_consumed_nonces[idx].nonce, sizeof(s_consumed_nonces[idx].nonce), "%s", nonce);
        s_consumed_nonces[idx].expiration = expiration;
    }
}

static int
generate_nonce_csprng(int64_t now, char* out, size_t out_size)
{
    if (!out || out_size < 32) {
        return -1;
    }
    unsigned char rnd[8] = {0};
    if (RAND_bytes(rnd, (int)sizeof(rnd)) != 1) {
        OPENSSL_cleanse(rnd, sizeof(rnd));
        CSILK_LOG_E("ai_confirmation: RAND_bytes failed, refusing weak fallback");
        return -1;
    }
    uint64_t rnd_val = 0;
    for (size_t i = 0; i < sizeof(rnd); i++) {
        rnd_val = (rnd_val << 8) | (uint64_t)rnd[i];
    }
    OPENSSL_cleanse(rnd, sizeof(rnd));
    snprintf(out, out_size, "nc%08lx%016llx", (unsigned long)now, (unsigned long long)rnd_val);
    return 0;
}

char*
ai_confirmation_create_bound_token(int64_t             user_id,
                                   int64_t             session_id,
                                   const char*         tool_name,
                                   const csilk_json_t* args,
                                   ai_risk_level_t     risk,
                                   int                 ttl_seconds)
{
    if (!tool_name || !tool_name[0]) {
        return NULL;
    }
    if (ttl_seconds == 0) {
        ttl_seconds = DEFAULT_TTL_SEC;
    }

    int64_t now = (int64_t)time(NULL);
    int64_t exp = now + ttl_seconds;

    char args_hash[65];
    ai_confirmation_hash_args(args, args_hash, sizeof(args_hash));

    /* Generate a random high-entropy Nonce (used in HMAC canonical and replay uniqueness, must use a CSPRNG) */
    char nonce[40];
    if (generate_nonce_csprng(now, nonce, sizeof(nonce)) != 0) {
        return NULL;
    }

    /* Canonical payload string */
    char canonical[512];
    snprintf(canonical,
             sizeof(canonical),
             "v2|%lld|%lld|%s|%s|%d|%lld|%s|%lld",
             (long long)user_id,
             (long long)session_id,
             tool_name,
             args_hash,
             (int)risk,
             (long long)now,
             nonce,
             (long long)exp);

    const char* secret = ai_confirmation_get_secret();
    if (!secret || secret[0] == '\0') {
        return NULL;
    }
    char mac[SHA256_DIGEST_LENGTH * 2 + 1];
    if (!compute_hmac_hex(canonical, secret, mac, sizeof(mac))) {
        return NULL;
    }

    /* Return format: v2.<canonical>.<mac> */
    size_t out_sz = strlen(canonical) + strlen(mac) + 16;
    char*  token = (char*)malloc(out_sz);
    if (!token) {
        return NULL;
    }
    snprintf(token, out_sz, "mf_v2.%s.%s", canonical, mac);
    return token;
}

static ai_confirmation_status_t
consume_nonce_atomic(const char* tok_nonce, int64_t tok_uid, int64_t tok_exp, int64_t now)
{
    csilk_db_pool_t* pool = db_get_pool();
    /* 8.1 Fast path: in-memory ring buffer check (when no DB, atomically check and record under lock to avoid TOCTOU race) */
    pthread_mutex_lock(&s_nonce_lock);
    if (is_nonce_consumed_locked(tok_nonce, now)) {
        pthread_mutex_unlock(&s_nonce_lock);
        return AI_CONFIRM_ERR_REPLAY;
    }
    if (!pool) {
        record_nonce_consumed_locked(tok_nonce, tok_exp);
        pthread_mutex_unlock(&s_nonce_lock);
        return AI_CONFIRM_OK;
    }
    pthread_mutex_unlock(&s_nonce_lock);

    /* 8.2 Persistence layer check: database query */
    if (pool) {
        char now_str[32];
        snprintf(now_str, sizeof(now_str), "%lld", (long long)now);
        const char*   params_chk[] = {tok_nonce, now_str, NULL};
        csilk_json_t* res_chk = csilk_db_query_param_json(
            pool,
            "SELECT 1 FROM ai_consumed_nonces WHERE nonce = ? AND expiration >= ?",
            params_chk);
        if (res_chk && csilk_json_array_size(res_chk) > 0) {
            csilk_json_free(res_chk);
            /* Backfill the in-memory ring cache */
            pthread_mutex_lock(&s_nonce_lock);
            record_nonce_consumed_locked(tok_nonce, tok_exp);
            pthread_mutex_unlock(&s_nonce_lock);
            return AI_CONFIRM_ERR_REPLAY;
        }
        if (res_chk) {
            csilk_json_free(res_chk);
        }
    }

    /* 8.3 Persist the consumption record to DB */
    if (pool) {
        char exp_str[32], uid_str[32];
        snprintf(exp_str, sizeof(exp_str), "%lld", (long long)tok_exp);
        snprintf(uid_str, sizeof(uid_str), "%lld", (long long)tok_uid);
        const char*   params_ins[] = {tok_nonce, exp_str, uid_str, NULL};
        csilk_json_t* res_ins = csilk_db_query_param_json(
            pool,
            "INSERT INTO ai_consumed_nonces (nonce, expiration, user_id) VALUES (?, ?, ?)",
            params_ins);
        if (!res_ins) {
            /* Primary key conflict indicates concurrent replay */
            return AI_CONFIRM_ERR_REPLAY;
        }
        csilk_json_free(res_ins);

        /* Low-frequency cleanup of expired Nonces (triggered once every 10 writes) */
        static _Atomic uint32_t s_gc_counter = 0;
        if ((++s_gc_counter % 10) == 0) {
            char old_str[32];
            snprintf(old_str, sizeof(old_str), "%lld", (long long)(now - 300));
            csilk_json_t* res_del =
                csilk_db_query_param_json(pool,
                                          "DELETE FROM ai_consumed_nonces WHERE expiration < ?",
                                          (const char*[]){old_str, NULL});
            if (res_del) {
                csilk_json_free(res_del);
            }
        }
    }

    /* 8.4 Update the in-memory ring buffer */
    pthread_mutex_lock(&s_nonce_lock);
    record_nonce_consumed_locked(tok_nonce, tok_exp);
    pthread_mutex_unlock(&s_nonce_lock);

    return AI_CONFIRM_OK;
}

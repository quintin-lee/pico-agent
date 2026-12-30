#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "infrastructure/config/secret.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <openssl/crypto.h>
#include <pthread.h>

#define MAX_TEST_OVERRIDES 32
#define TLS_BUF_SIZE 2048
#define ENV_PREFIX "PICO_AGENT_"
#define ENV_PREFIX_LEN 11

typedef struct {
    char key[128];
    char value[1024];
} test_override_t;

static pthread_mutex_t   s_secret_lock = PTHREAD_MUTEX_INITIALIZER;
static secret_manager_fn s_secret_manager = NULL;
static test_override_t   s_test_overrides[MAX_TEST_OVERRIDES];
static size_t            s_override_count = 0;
static bool              s_test_mode = false;
static bool              s_test_mode_initialized = false;

static _Thread_local char   s_tls_secret_ring[4][TLS_BUF_SIZE];
static _Thread_local size_t s_tls_secret_idx = 0;
static _Thread_local char   s_tls_env_ring[4][TLS_BUF_SIZE];
static _Thread_local size_t s_tls_env_idx = 0;

static const char* const FORBIDDEN_PATTERNS[] = {
    "change-me", "default-secret", "hard-coded-secret", "replace-with-", NULL};

/* HS256 signing keys must carry at least 256 bits of entropy, so the stored
 * secret must be >= 32 characters even when it matches no placeholder. */
#define JWT_SECRET_MIN_LEN 32

static void
init_test_mode_from_env(void)
{
    if (s_test_mode_initialized) {
        return;
    }
    const char* env_test = getenv("PICO_AGENT_TEST");
    const char* env_ci = getenv("CI");
    if ((env_test && env_test[0] && strcmp(env_test, "0") != 0) ||
        (env_ci && env_ci[0] && strcmp(env_ci, "0") != 0)) {
        s_test_mode = true;
    }
    s_test_mode_initialized = true;
}

void
config_secret_set_test_mode(bool enabled)
{
    pthread_mutex_lock(&s_secret_lock);
    s_test_mode = enabled;
    s_test_mode_initialized = true;
    pthread_mutex_unlock(&s_secret_lock);
}

bool
config_secret_is_test_mode(void)
{
    pthread_mutex_lock(&s_secret_lock);
    init_test_mode_from_env();
    bool mode = s_test_mode;
    pthread_mutex_unlock(&s_secret_lock);
    return mode;
}

void
config_secret_set_manager(secret_manager_fn fn)
{
    pthread_mutex_lock(&s_secret_lock);
    s_secret_manager = fn;
    pthread_mutex_unlock(&s_secret_lock);
}

void
config_secret_set_test_override(const char* key, const char* value)
{
    if (!key || !key[0]) {
        return;
    }
    pthread_mutex_lock(&s_secret_lock);
    s_test_mode = true;
    s_test_mode_initialized = true;

    for (size_t i = 0; i < s_override_count; i++) {
        if (strcasecmp(s_test_overrides[i].key, key) == 0) {
            if (value) {
                strncpy(s_test_overrides[i].value, value, sizeof(s_test_overrides[i].value) - 1);
                s_test_overrides[i].value[sizeof(s_test_overrides[i].value) - 1] = '\0';
            } else {
                /* Remove override */
                s_test_overrides[i] = s_test_overrides[s_override_count - 1];
                s_override_count--;
            }
            pthread_mutex_unlock(&s_secret_lock);
            return;
        }
    }

    if (value && s_override_count < MAX_TEST_OVERRIDES) {
        strncpy(s_test_overrides[s_override_count].key,
                key,
                sizeof(s_test_overrides[s_override_count].key) - 1);
        s_test_overrides[s_override_count].key[sizeof(s_test_overrides[s_override_count].key) - 1] =
            '\0';
        strncpy(s_test_overrides[s_override_count].value,
                value,
                sizeof(s_test_overrides[s_override_count].value) - 1);
        s_test_overrides[s_override_count]
            .value[sizeof(s_test_overrides[s_override_count].value) - 1] = '\0';
        s_override_count++;
    }
    pthread_mutex_unlock(&s_secret_lock);
}

void
config_secret_clear_test_overrides(void)
{
    pthread_mutex_lock(&s_secret_lock);
    s_override_count = 0;
    pthread_mutex_unlock(&s_secret_lock);
}

static bool
contains_forbidden_pattern(const char* val)
{
    if (!val) {
        return false;
    }
    for (int i = 0; FORBIDDEN_PATTERNS[i] != NULL; i++) {
        if (strcasestr(val, FORBIDDEN_PATTERNS[i]) != NULL) {
            return true;
        }
    }
    return false;
}

static int
read_secret_from_file(const char* filepath, char* out, size_t out_size)
{
    if (!filepath || !filepath[0] || !out || out_size == 0) {
        return -1;
    }
    FILE* fp = fopen(filepath, "r");
    if (!fp) {
        return -1;
    }

    size_t n = fread(out, 1, out_size - 1, fp);
    fclose(fp);
    out[n] = '\0';

    /* Strip trailing newlines and whitespace */
    while (n > 0 &&
           (out[n - 1] == '\r' || out[n - 1] == '\n' || out[n - 1] == ' ' || out[n - 1] == '\t')) {
        out[--n] = '\0';
    }

    return (n > 0) ? 0 : -1;
}

const char*
config_secret_get(const char* key, char* out, size_t out_size)
{
    if (!key || !key[0]) {
        return NULL;
    }

    char*  target_buf = out ? out : s_tls_secret_ring[(s_tls_secret_idx++) & 3];
    size_t target_sz = out ? out_size : sizeof(s_tls_secret_ring[0]);
    target_buf[0] = '\0';

    pthread_mutex_lock(&s_secret_lock);
    init_test_mode_from_env();
    bool is_test = s_test_mode;

    /* 1. Check memory test overrides (Test Overrides) */
    for (size_t i = 0; i < s_override_count; i++) {
        if (strcasecmp(s_test_overrides[i].key, key) == 0 ||
            (strncasecmp(key, ENV_PREFIX, ENV_PREFIX_LEN) == 0 &&
             strcasecmp(s_test_overrides[i].key, key + ENV_PREFIX_LEN) == 0)) {
            strncpy(target_buf, s_test_overrides[i].value, target_sz - 1);
            target_buf[target_sz - 1] = '\0';
            pthread_mutex_unlock(&s_secret_lock);
            return target_buf;
        }
    }

    /* 2. Check the external Secret Manager callback */
    if (s_secret_manager) {
        if (s_secret_manager(key, target_buf, target_sz) == 0 && target_buf[0] != '\0') {
            pthread_mutex_unlock(&s_secret_lock);
            goto validate_and_return;
        }
    }
    pthread_mutex_unlock(&s_secret_lock);

    /* 3. Environment Provider */
    /* Try the key's original name */
    const char* env_val = getenv(key);
    /* Try the prefixed name PICO_AGENT_<KEY> */
    if (!env_val && strncasecmp(key, ENV_PREFIX, ENV_PREFIX_LEN) != 0) {
        char full_env[128];
        snprintf(full_env, sizeof(full_env), "%s%s", ENV_PREFIX, key);
        env_val = getenv(full_env);
    }
    /* If the passed parameter already has the PICO_AGENT_ prefix, try stripping it */
    if (!env_val && strncasecmp(key, ENV_PREFIX, ENV_PREFIX_LEN) == 0) {
        env_val = getenv(key + ENV_PREFIX_LEN);
    }

    if (env_val && env_val[0] != '\0') {
        strncpy(target_buf, env_val, target_sz - 1);
        target_buf[target_sz - 1] = '\0';
        goto validate_and_return;
    }

    /* 4. Filesystem Secret Provider (File Provider) */
    /* 4a. Check <KEY>_FILE or PICO_AGENT_<KEY>_FILE env variable for a path */
    char file_env[128];
    if (strncasecmp(key, ENV_PREFIX, ENV_PREFIX_LEN) == 0) {
        snprintf(file_env, sizeof(file_env), "%s_FILE", key);
    } else {
        snprintf(file_env, sizeof(file_env), "%s%s_FILE", ENV_PREFIX, key);
    }
    const char* custom_file = getenv(file_env);
    if (custom_file && custom_file[0] != '\0') {
        if (read_secret_from_file(custom_file, target_buf, target_sz) == 0) {
            goto validate_and_return;
        }
    }

    /* 4b. Check the standard container mount path: /run/secrets/<key_lower> */
    const char* pure_name =
        (strncasecmp(key, ENV_PREFIX, ENV_PREFIX_LEN) == 0) ? (key + ENV_PREFIX_LEN) : key;
    char        lower_name[64];
    size_t      klen = strlen(pure_name);
    if (klen > 0 && klen < sizeof(lower_name)) {
        for (size_t i = 0; i < klen; i++) {
            unsigned char ch = (unsigned char)pure_name[i];
            if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                  (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) {
                return NULL;
            }
            lower_name[i] = (char)tolower(ch);
        }
        lower_name[klen] = '\0';

        char secret_path[256];
        /* /run/secrets/xxx (Docker / Kubernetes secret mount) */
        snprintf(secret_path, sizeof(secret_path), "/run/secrets/%s", lower_name);
        if (read_secret_from_file(secret_path, target_buf, target_sz) == 0) {
            goto validate_and_return;
        }

        /* config/secrets/xxx (local secure directory) */
        snprintf(secret_path, sizeof(secret_path), "config/secrets/%s", lower_name);
        if (read_secret_from_file(secret_path, target_buf, target_sz) == 0) {
            goto validate_and_return;
        }
    }

    return NULL;

validate_and_return:
    /* 5. Production safety check: forbid default placeholder weak secrets outside test mode */
    if (!is_test && contains_forbidden_pattern(target_buf)) {
        fprintf(stderr,
                "[CRITICAL SECURITY ERROR] Secret '%s' matched forbidden default pattern. "
                "Production execution refused! Please configure a secure secret.\n",
                key);
        target_buf[0] = '\0';
        return NULL;
    }

    return target_buf;
}

const char*
config_env_get(const char* key, char* out, size_t out_size, const char* default_val)
{
    if (!key || !key[0]) {
        return default_val;
    }

    char*  target_buf = out ? out : s_tls_env_ring[(s_tls_env_idx++) & 3];
    size_t target_sz = out ? out_size : sizeof(s_tls_env_ring[0]);
    target_buf[0] = '\0';

    /* First try the Secret Provider (including values configured in files or an external manager) */
    const char* sec = config_secret_get(key, target_buf, target_sz);
    if (sec && sec[0] != '\0') {
        return sec;
    }

    /* Plain environment variable lookup */
    const char* val = getenv(key);
    if (!val && strncasecmp(key, ENV_PREFIX, ENV_PREFIX_LEN) != 0) {
        char full_env[128];
        snprintf(full_env, sizeof(full_env), "%s%s", ENV_PREFIX, key);
        val = getenv(full_env);
    }
    if (!val && strncasecmp(key, ENV_PREFIX, ENV_PREFIX_LEN) == 0) {
        val = getenv(key + ENV_PREFIX_LEN);
    }

    if (val && val[0] != '\0') {
        strncpy(target_buf, val, target_sz - 1);
        target_buf[target_sz - 1] = '\0';
        return target_buf;
    }

    if (default_val) {
        strncpy(target_buf, default_val, target_sz - 1);
        target_buf[target_sz - 1] = '\0';
        return target_buf;
    }

    return NULL;
}

bool
config_secret_is_valid(const char* key)
{
    char        buf[128] = {0};
    const char* val = config_secret_get(key, buf, sizeof(buf));
    bool        ok = (val != NULL && val[0] != '\0');
    if (ok && key && strcmp(key, "JWT_SECRET") == 0 && strlen(val) < JWT_SECRET_MIN_LEN) {
        fprintf(stderr,
                "[CRITICAL SECURITY ERROR] JWT_SECRET is weaker than %d characters "
                "(HS256 requires >= 256 bits of key entropy). "
                "Generate one with: openssl rand -hex 32\n",
                JWT_SECRET_MIN_LEN);
        ok = false;
    }
    OPENSSL_cleanse(buf, sizeof(buf));
    return ok;
}

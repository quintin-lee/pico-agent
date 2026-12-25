/**
 * @file payload_crypto_state.c
 * @brief AES-256-GCM primitives, Nonce replay cache and decryption-failure IP penalty bucket implementation
 */

#include "interfaces/http/middlewares/payload_crypto_state.h"
#include "infrastructure/config/secret.h"
#include "interfaces/http/middlewares/payload_crypto_middleware.h"
#include <limits.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define MF_GCM_IV_LEN 12
#define MF_GCM_TAG_LEN 16
#define MF_NONCE_TTL_SEC 120
#define MF_NONCE_BUCKETS 256
#define MF_NONCE_WAYS 32
#define MF_FAIL_WINDOW_SEC 60
#define MF_FAIL_MAX_COUNT 10
#define MF_FAIL_BUCKET_CAP 1024

static int64_t
mono_sec(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return (int64_t)time(NULL);
    }
    return (int64_t)ts.tv_sec;
}

/* =========================================================================
 * Nonce Replay Cache (256-bucket x 32-way set-associative)
 * ========================================================================= */

typedef struct {
    bool    active;
    int64_t seen_at;
    char    key[96];
} nonce_slot_t;

static nonce_slot_t    g_nonce_cache[MF_NONCE_BUCKETS][MF_NONCE_WAYS];
static pthread_mutex_t g_nonce_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t  g_nonce_seed_once = PTHREAD_ONCE_INIT;
static uint32_t        g_nonce_seed = 2166136261u;

static void
nonce_seed_init(void)
{
    uint32_t rnd = 0;
    if (RAND_bytes((unsigned char*)&rnd, sizeof(rnd)) == 1 && rnd != 0) {
        g_nonce_seed = rnd;
    } else {
        g_nonce_seed ^= (uint32_t)mono_sec() ^ (uint32_t)(uintptr_t)&g_nonce_cache;
    }
}

static uint32_t
fnv1a_32_keyed(const char* s)
{
    pthread_once(&g_nonce_seed_once, nonce_seed_init);
    uint32_t h = g_nonce_seed;
    for (; *s; s++) {
        h ^= (uint8_t)*s;
        h *= 16777619u;
    }
    return h;
}

bool
mf_nonce_exists(const char* kid, const char* nonce)
{
    char composite[96];
    int  n = snprintf(composite, sizeof(composite), "%s|%s", kid, nonce);
    if (n <= 0 || (size_t)n >= sizeof(composite)) {
        return true;
    }
    uint32_t      bidx = fnv1a_32_keyed(composite) & (MF_NONCE_BUCKETS - 1u);
    nonce_slot_t* ways = g_nonce_cache[bidx];
    int64_t       now = mono_sec();
    bool          found = false;
    pthread_mutex_lock(&g_nonce_mutex);
    for (int i = 0; i < MF_NONCE_WAYS; i++) {
        if (ways[i].active && (now - ways[i].seen_at) <= MF_NONCE_TTL_SEC &&
            strcmp(ways[i].key, composite) == 0) {
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_nonce_mutex);
    return found;
}

int
mf_nonce_check_and_insert_ex(const char* kid, const char* nonce)
{
    char composite[96];
    int  n = snprintf(composite, sizeof(composite), "%s|%s", kid, nonce);
    if (n <= 0 || (size_t)n >= sizeof(composite)) {
        return -1;
    }

    uint32_t      bidx = fnv1a_32_keyed(composite) & (MF_NONCE_BUCKETS - 1u);
    nonce_slot_t* ways = g_nonce_cache[bidx];
    int64_t       now = mono_sec();

    pthread_mutex_lock(&g_nonce_mutex);
    int target_idx = -1;
    for (int i = 0; i < MF_NONCE_WAYS; i++) {
        if (!ways[i].active) {
            if (target_idx < 0) {
                target_idx = i;
            }
            continue;
        }
        if ((now - ways[i].seen_at) > MF_NONCE_TTL_SEC) {
            ways[i].active = false;
            if (target_idx < 0) {
                target_idx = i;
            }
            continue;
        }
        if (strcmp(ways[i].key, composite) == 0) {
            pthread_mutex_unlock(&g_nonce_mutex);
            return -1;
        }
    }
    if (target_idx < 0) {
        pthread_mutex_unlock(&g_nonce_mutex);
        return -2;
    }
    ways[target_idx].active = true;
    ways[target_idx].seen_at = now;
    snprintf(ways[target_idx].key, sizeof(ways[target_idx].key), "%s", composite);
    pthread_mutex_unlock(&g_nonce_mutex);
    return 0;
}

bool
mf_nonce_check_and_insert(const char* kid, const char* nonce)
{
    return mf_nonce_check_and_insert_ex(kid, nonce) == 0;
}

/* =========================================================================
 * Decrypt-Failure IP Penalty Rate Limiter
 * ========================================================================= */

typedef struct {
    bool    active;
    char    ip[64];
    int64_t ts[MF_FAIL_MAX_COUNT];
    int     head;
    int     count;
    int64_t last_seen;
} fail_bucket_t;

static fail_bucket_t   g_fail_buckets[MF_FAIL_BUCKET_CAP];
static pthread_mutex_t g_fail_mutex = PTHREAD_MUTEX_INITIALIZER;

static bool
should_trust_proxy(void)
{
    char        buf[16] = {0};
    const char* v = config_env_get("TRUST_PROXY", buf, sizeof(buf), NULL);
    if (!v || !v[0]) {
        v = getenv("PICO_AGENT_TRUST_PROXY");
    }
    return v && (strcmp(v, "1") == 0 || strcasecmp(v, "true") == 0 || strcasecmp(v, "yes") == 0);
}

static void
sanitize_client_ip(const char* raw, char* out, size_t out_cap)
{
    out[0] = '\0';
    if (!raw || out_cap == 0) {
        return;
    }
    while (*raw == ' ' || *raw == '\t') {
        raw++;
    }
    size_t n = 0;
    while (raw[n] && raw[n] != ' ' && raw[n] != '\t' && raw[n] != ',' &&
           raw[n] != '\r' && raw[n] != '\n' && n + 1 < out_cap) {
        out[n] = raw[n];
        n++;
    }
    out[n] = '\0';
}

static bool
extract_rightmost_xff_sanitized(const char* xff, char* out, size_t out_cap)
{
    if (!xff || !xff[0]) {
        return false;
    }
    const char* end = xff + strlen(xff);
    while (end > xff && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == ',')) {
        end--;
    }
    if (end == xff) {
        return false;
    }
    const char* start = end;
    while (start > xff && start[-1] != ',') {
        start--;
    }
    while (start < end && (*start == ' ' || *start == '\t')) {
        start++;
    }
    size_t len = (size_t)(end - start);
    if (len == 0 || len >= 128) {
        return false;
    }
    char tok[128];
    memcpy(tok, start, len);
    tok[len] = '\0';
    sanitize_client_ip(tok, out, out_cap);
    return out[0] != '\0';
}

void
mf_effective_client_ip(csilk_ctx_t* c, char* out, size_t out_cap)
{
    if (!out || out_cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!c) {
        snprintf(out, out_cap, "unknown");
        return;
    }

    bool trust_proxy = should_trust_proxy();
    if (trust_proxy) {
        char        hdr_pref[32] = {0};
        const char* pref = config_env_get("TRUST_PROXY_HEADER", hdr_pref, sizeof(hdr_pref), NULL);
        bool        prefer_xreal = (pref && strcasecmp(pref, "x-real-ip") == 0);
        if (prefer_xreal) {
            const char* xreal = csilk_ctx_get_header(c, "X-Real-IP");
            if (xreal && xreal[0]) {
                sanitize_client_ip(xreal, out, out_cap);
                if (out[0]) {
                    return;
                }
            }
        }
        const char* xff = csilk_ctx_get_header(c, "X-Forwarded-For");
        if (extract_rightmost_xff_sanitized(xff, out, out_cap)) {
            return;
        }
        if (!prefer_xreal) {
            const char* xreal = csilk_ctx_get_header(c, "X-Real-IP");
            if (xreal && xreal[0]) {
                sanitize_client_ip(xreal, out, out_cap);
                if (out[0]) {
                    return;
                }
            }
        }
    }

    bool has_xff = false;
    bool has_xreal = false;
    char xff_save[256] = {0};
    char xreal_save[128] = {0};
    if (!trust_proxy) {
        const char* orig_xff = csilk_ctx_get_header(c, "X-Forwarded-For");
        if (orig_xff && orig_xff[0]) {
            snprintf(xff_save, sizeof(xff_save), "%s", orig_xff);
            has_xff = true;
            csilk_ctx_set_request_header(c, "X-Forwarded-For", "");
        }
        const char* orig_xreal = csilk_ctx_get_header(c, "X-Real-IP");
        if (orig_xreal && orig_xreal[0]) {
            snprintf(xreal_save, sizeof(xreal_save), "%s", orig_xreal);
            has_xreal = true;
            csilk_ctx_set_request_header(c, "X-Real-IP", "");
        }
    }

    const char* ip = csilk_ctx_get_client_ip(c);
    snprintf(out, out_cap, "%s", (ip && ip[0]) ? ip : "unknown");

    if (has_xff) {
        csilk_ctx_set_request_header(c, "X-Forwarded-For", xff_save);
    }
    if (has_xreal) {
        csilk_ctx_set_request_header(c, "X-Real-IP", xreal_save);
    }
}

static void
fail_bucket_prune(fail_bucket_t* b, int64_t now)
{
    while (b->count > 0 && (now - b->ts[b->head]) > MF_FAIL_WINDOW_SEC) {
        b->head = (b->head + 1) % MF_FAIL_MAX_COUNT;
        b->count--;
    }
}

bool
mf_ip_is_penalized(const char* ip)
{
    int64_t now = mono_sec();
    bool    blocked = false;

    pthread_mutex_lock(&g_fail_mutex);
    for (int i = 0; i < MF_FAIL_BUCKET_CAP; i++) {
        fail_bucket_t* b = &g_fail_buckets[i];
        if (!b->active) {
            continue;
        }
        fail_bucket_prune(b, now);
        if (b->count == 0 && (now - b->last_seen) > MF_FAIL_WINDOW_SEC) {
            b->active = false;
            continue;
        }
        if (strcmp(b->ip, ip) == 0) {
            blocked = (b->count >= MF_FAIL_MAX_COUNT);
            break;
        }
    }
    pthread_mutex_unlock(&g_fail_mutex);
    return blocked;
}

void
mf_ip_record_decrypt_failure(const char* ip)
{
    int64_t now = mono_sec();
    pthread_mutex_lock(&g_fail_mutex);
    int empty_idx = -1;
    int victim_idx = 0;

    fail_bucket_t* found = NULL;
    for (int i = 0; i < MF_FAIL_BUCKET_CAP; i++) {
        fail_bucket_t* b = &g_fail_buckets[i];
        if (!b->active) {
            if (empty_idx < 0) {
                empty_idx = i;
            }
            continue;
        }
        fail_bucket_prune(b, now);
        if (b->count == 0 && (now - b->last_seen) > MF_FAIL_WINDOW_SEC) {
            b->active = false;
            if (empty_idx < 0) {
                empty_idx = i;
            }
            continue;
        }
        if (strcmp(b->ip, ip) == 0) {
            found = b;
            break;
        }
        if (!g_fail_buckets[victim_idx].active ||
            b->last_seen < g_fail_buckets[victim_idx].last_seen) {
            victim_idx = i;
        }
    }

    if (!found) {
        int slot = (empty_idx >= 0) ? empty_idx : victim_idx;
        found = &g_fail_buckets[slot];
        memset(found, 0, sizeof(*found));
        found->active = true;
        snprintf(found->ip, sizeof(found->ip), "%s", ip);
    }

    if (found->count < MF_FAIL_MAX_COUNT) {
        int tail = (found->head + found->count) % MF_FAIL_MAX_COUNT;
        found->ts[tail] = now;
        found->count++;
    } else {
        found->ts[found->head] = now;
        found->head = (found->head + 1) % MF_FAIL_MAX_COUNT;
    }
    found->last_seen = now;
    pthread_mutex_unlock(&g_fail_mutex);
}

void
payload_crypto_reset_state(void)
{
    pthread_mutex_lock(&g_nonce_mutex);
    memset(g_nonce_cache, 0, sizeof(g_nonce_cache));
    pthread_mutex_unlock(&g_nonce_mutex);

    pthread_mutex_lock(&g_fail_mutex);
    memset(g_fail_buckets, 0, sizeof(g_fail_buckets));
    pthread_mutex_unlock(&g_fail_mutex);
}

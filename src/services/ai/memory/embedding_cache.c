#include "services/ai/memory/embedding_cache.h"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define EMB_CACHE_CAP 256
#define EMB_CACHE_TTL_SEC 1800
#define EMB_CB_CAP 16
#define EMB_CB_THRESHOLD 3
#define EMB_CB_COOLDOWN_SEC 60

typedef struct {
    bool     used;
    uint64_t hash;
    char*    key_str;
    float*   vec;
    size_t   dim;
    time_t   stored_at;
    uint64_t last_used_seq;
} emb_cache_slot_t;

typedef struct {
    bool   used;
    char   ep_key[640];
    int    consecutive_failures;
    time_t open_until;
} emb_cb_slot_t;

static emb_cache_slot_t s_cache[EMB_CACHE_CAP];
static uint64_t         s_lru_seq = 0;
static pthread_mutex_t  s_cache_lock = PTHREAD_MUTEX_INITIALIZER;

static emb_cb_slot_t   s_cb[EMB_CB_CAP];
static pthread_mutex_t s_cb_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t
fnv1a_64_str(const char* s)
{
    uint64_t h = 14695981039346656037ULL;
    if (!s) {
        return h;
    }
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

static char*
build_cache_key(const ai_embedding_endpoint_t* ep,
                const char*                    input_type,
                const char*                    text,
                uint64_t*                      out_hash)
{
    const char* bu = (ep && ep->base_url[0]) ? ep->base_url : "";
    const char* md = (ep && ep->model[0]) ? ep->model : "";
    const char* it = (input_type && input_type[0]) ? input_type : "query";
    const char* tx = text ? text : "";
    size_t      cap = strlen(bu) + strlen(md) + strlen(it) + strlen(tx) + 8;
    char*       key = (char*)malloc(cap);
    if (!key) {
        return NULL;
    }
    snprintf(key, cap, "%s\x1f%s\x1f%s\x1f%s", bu, md, it, tx);
    if (out_hash) {
        *out_hash = fnv1a_64_str(key);
    }
    return key;
}

static void
free_cache_slot(emb_cache_slot_t* s)
{
    free(s->key_str);
    free(s->vec);
    memset(s, 0, sizeof(*s));
}

void
ai_embedding_cache_reset(void)
{
    pthread_mutex_lock(&s_cache_lock);
    for (size_t i = 0; i < EMB_CACHE_CAP; i++) {
        if (s_cache[i].used) {
            free_cache_slot(&s_cache[i]);
        }
    }
    s_lru_seq = 0;
    pthread_mutex_unlock(&s_cache_lock);

    pthread_mutex_lock(&s_cb_lock);
    memset(s_cb, 0, sizeof(s_cb));
    pthread_mutex_unlock(&s_cb_lock);
}

bool
ai_embedding_cache_lookup(const ai_embedding_endpoint_t* ep,
                          const char*                    input_type,
                          const char*                    text,
                          float**                        out_vec,
                          size_t*                        out_dim)
{
    if (out_vec) {
        *out_vec = NULL;
    }
    if (out_dim) {
        *out_dim = 0;
    }
    if (!ep || !text || !text[0] || !out_vec || !out_dim) {
        return false;
    }
    uint64_t h = 0;
    char*    key = build_cache_key(ep, input_type, text, &h);
    if (!key) {
        return false;
    }

    bool   hit = false;
    time_t now = time(NULL);
    pthread_mutex_lock(&s_cache_lock);
    for (size_t i = 0; i < EMB_CACHE_CAP; i++) {
        if (!s_cache[i].used || s_cache[i].hash != h) {
            continue;
        }
        if ((now - s_cache[i].stored_at) >= EMB_CACHE_TTL_SEC) {
            free_cache_slot(&s_cache[i]);
            continue;
        }
        if (s_cache[i].key_str && strcmp(s_cache[i].key_str, key) == 0 && s_cache[i].vec &&
            s_cache[i].dim > 0) {
            float* copy = (float*)malloc(s_cache[i].dim * sizeof(float));
            if (copy) {
                memcpy(copy, s_cache[i].vec, s_cache[i].dim * sizeof(float));
                *out_vec = copy;
                *out_dim = s_cache[i].dim;
                s_cache[i].last_used_seq = ++s_lru_seq;
                hit = true;
            }
            break;
        }
    }
    pthread_mutex_unlock(&s_cache_lock);
    free(key);
    return hit;
}

void
ai_embedding_cache_store(const ai_embedding_endpoint_t* ep,
                         const char*                    input_type,
                         const char*                    text,
                         const float*                   vec,
                         size_t                         dim)
{
    if (!ep || !text || !text[0] || !vec || dim == 0 || dim > 8192) {
        return;
    }
    uint64_t h = 0;
    char*    key = build_cache_key(ep, input_type, text, &h);
    if (!key) {
        return;
    }
    float* copy = (float*)malloc(dim * sizeof(float));
    if (!copy) {
        free(key);
        return;
    }
    memcpy(copy, vec, dim * sizeof(float));

    time_t now = time(NULL);
    pthread_mutex_lock(&s_cache_lock);
    ssize_t target = -1;
    ssize_t lru_idx = 0;
    for (size_t i = 0; i < EMB_CACHE_CAP; i++) {
        if (s_cache[i].used && s_cache[i].hash == h && s_cache[i].key_str &&
            strcmp(s_cache[i].key_str, key) == 0) {
            target = (ssize_t)i;
            break;
        }
        if (!s_cache[i].used && target < 0) {
            target = (ssize_t)i;
        }
        if (s_cache[i].used &&
            (!s_cache[lru_idx].used || s_cache[i].last_used_seq < s_cache[lru_idx].last_used_seq)) {
            lru_idx = (ssize_t)i;
        }
    }
    if (target < 0) {
        target = lru_idx;
    }
    if (s_cache[target].used) {
        free_cache_slot(&s_cache[target]);
    }
    s_cache[target].used = true;
    s_cache[target].hash = h;
    s_cache[target].key_str = key;
    s_cache[target].vec = copy;
    s_cache[target].dim = dim;
    s_cache[target].stored_at = now;
    s_cache[target].last_used_seq = ++s_lru_seq;
    pthread_mutex_unlock(&s_cache_lock);
}

static void
format_ep_key(const ai_embedding_endpoint_t* ep, char* out, size_t out_sz)
{
    snprintf(out,
             out_sz,
             "%s|%s",
             (ep && ep->base_url[0]) ? ep->base_url : "",
             (ep && ep->model[0]) ? ep->model : "");
}

bool
ai_embedding_cb_allow(const ai_embedding_endpoint_t* ep)
{
    if (!ep) {
        return false;
    }
    char ek[640];
    format_ep_key(ep, ek, sizeof(ek));
    time_t now = time(NULL);
    bool   allowed = true;

    pthread_mutex_lock(&s_cb_lock);
    for (size_t i = 0; i < EMB_CB_CAP; i++) {
        if (s_cb[i].used && strcmp(s_cb[i].ep_key, ek) == 0) {
            if (s_cb[i].open_until > 0 && now < s_cb[i].open_until) {
                allowed = false;
            }
            break;
        }
    }
    pthread_mutex_unlock(&s_cb_lock);
    return allowed;
}

void
ai_embedding_cb_record_success(const ai_embedding_endpoint_t* ep)
{
    if (!ep) {
        return;
    }
    char ek[640];
    format_ep_key(ep, ek, sizeof(ek));
    pthread_mutex_lock(&s_cb_lock);
    for (size_t i = 0; i < EMB_CB_CAP; i++) {
        if (s_cb[i].used && strcmp(s_cb[i].ep_key, ek) == 0) {
            s_cb[i].consecutive_failures = 0;
            s_cb[i].open_until = 0;
            break;
        }
    }
    pthread_mutex_unlock(&s_cb_lock);
}

void
ai_embedding_cb_record_failure(const ai_embedding_endpoint_t* ep)
{
    if (!ep) {
        return;
    }
    char ek[640];
    format_ep_key(ep, ek, sizeof(ek));
    time_t now = time(NULL);

    pthread_mutex_lock(&s_cb_lock);
    ssize_t slot = -1;
    ssize_t free_slot = -1;
    for (size_t i = 0; i < EMB_CB_CAP; i++) {
        if (s_cb[i].used && strcmp(s_cb[i].ep_key, ek) == 0) {
            slot = (ssize_t)i;
            break;
        }
        if (!s_cb[i].used && free_slot < 0) {
            free_slot = (ssize_t)i;
        }
    }
    if (slot < 0) {
        slot = (free_slot >= 0) ? free_slot : 0;
        memset(&s_cb[slot], 0, sizeof(s_cb[slot]));
        s_cb[slot].used = true;
        snprintf(s_cb[slot].ep_key, sizeof(s_cb[slot].ep_key), "%s", ek);
    }
    s_cb[slot].consecutive_failures++;
    if (s_cb[slot].consecutive_failures >= EMB_CB_THRESHOLD) {
        s_cb[slot].open_until = now + EMB_CB_COOLDOWN_SEC;
    }
    pthread_mutex_unlock(&s_cb_lock);
}

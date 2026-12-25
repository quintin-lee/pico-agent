#include "services/ai/tools/web_search_internal.h"
#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


pthread_mutex_t    pico_ws_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int s_ws_mode = 0; /* 0=live, 1=cached, 2=disabled */

#define WS_CACHE_MAX_ENTRIES 32
#define WS_CACHE_TTL_SEC     900 /* 15 minutes */

typedef struct {
    bool    used;
    char    key[512];
    int64_t stored_at;
    char*   json_result;
} ws_cache_entry_t;

static ws_cache_entry_t s_ws_cache[WS_CACHE_MAX_ENTRIES];

void
ai_web_search_set_mode(const char* mode)
{
    int next = atomic_load_explicit(&s_ws_mode, memory_order_acquire);
    if (!mode || !mode[0] || strcasecmp(mode, "live") == 0) {
        next = 0;
    } else if (strcasecmp(mode, "cached") == 0) {
        next = 1;
    } else if (strcasecmp(mode, "disabled") == 0) {
        next = 2;
    }
    atomic_store_explicit(&s_ws_mode, next, memory_order_release);
}

const char*
ai_web_search_get_mode(void)
{
    switch (atomic_load_explicit(&s_ws_mode, memory_order_acquire)) {
    case 1:
        return "cached";
    case 2:
        return "disabled";
    default:
        return "live";
    }
}

void
ai_web_search_clear_cache(void)
{
    pthread_mutex_lock(&pico_ws_cache_lock);
    for (int i = 0; i < WS_CACHE_MAX_ENTRIES; i++) {
        free(s_ws_cache[i].json_result);
        memset(&s_ws_cache[i], 0, sizeof(s_ws_cache[i]));
    }
    pthread_mutex_unlock(&pico_ws_cache_lock);
}

static void
pico_ws_cache_make_key(const char* query, size_t num_results, char* out, size_t cap)
{
    snprintf(out, cap, "%zu:%s", num_results, query ? query : "");
}

char*
pico_ws_cache_lookup(const char* query, size_t num_results)
{
    char    key[512];
    pico_ws_cache_make_key(query, num_results, key, sizeof(key));
    int64_t now = (int64_t)time(NULL);
    char*   hit = NULL;
    pthread_mutex_lock(&pico_ws_cache_lock);
    for (int i = 0; i < WS_CACHE_MAX_ENTRIES; i++) {
        if (!s_ws_cache[i].used) {
            continue;
        }
        if (now - s_ws_cache[i].stored_at > WS_CACHE_TTL_SEC) {
            free(s_ws_cache[i].json_result);
            memset(&s_ws_cache[i], 0, sizeof(s_ws_cache[i]));
            continue;
        }
        if (strcmp(s_ws_cache[i].key, key) == 0 && s_ws_cache[i].json_result) {
            hit = strdup(s_ws_cache[i].json_result);
            break;
        }
    }
    pthread_mutex_unlock(&pico_ws_cache_lock);
    return hit;
}

void
pico_ws_cache_store(const char* query, size_t num_results, const char* json_result)
{
    if (!query || !query[0] || !json_result || !json_result[0]) {
        return;
    }
    char key[512];
    pico_ws_cache_make_key(query, num_results, key, sizeof(key));
    int64_t now = (int64_t)time(NULL);
    pthread_mutex_lock(&pico_ws_cache_lock);
    int slot = -1;
    int oldest = 0;
    for (int i = 0; i < WS_CACHE_MAX_ENTRIES; i++) {
        if (s_ws_cache[i].used && strcmp(s_ws_cache[i].key, key) == 0) {
            slot = i;
            break;
        }
        if (!s_ws_cache[i].used && slot < 0) {
            slot = i;
        }
        if (s_ws_cache[i].stored_at < s_ws_cache[oldest].stored_at) {
            oldest = i;
        }
    }
    if (slot < 0) {
        slot = oldest;
    }
    free(s_ws_cache[slot].json_result);
    s_ws_cache[slot].used = true;
    snprintf(s_ws_cache[slot].key, sizeof(s_ws_cache[slot].key), "%s", key);
    s_ws_cache[slot].stored_at = now;
    s_ws_cache[slot].json_result = strdup(json_result);
    pthread_mutex_unlock(&pico_ws_cache_lock);
}

int
ai_web_search_cache_put_for_test(const char* query, size_t num_results, const char* json_result)
{
    pico_ws_cache_store(query, num_results, json_result);
    return 0;
}

char*
ai_web_search_cache_get_for_test(const char* query, size_t num_results)
{
    return pico_ws_cache_lookup(query, num_results);
}

csilk_json_t*
pico_ws_search_via_searxng(const char* base_url,
                   const char* encoded_q,
                   size_t      num_results,
                   const volatile bool* cancel_token)
{
    if (!base_url || !base_url[0] || !encoded_q) {
        return NULL;
    }
    char url[2048];
    const char* sep = strchr(base_url, '?') ? "&" : "?";
    if (snprintf(url, sizeof(url), "%s%sq=%s&format=json", base_url, sep, encoded_q) >=
        (int)sizeof(url)) {
        return NULL;
    }
    char*  body = NULL;
    size_t body_len = 0;
    long   http_code = 0;
    if (mf_web_curl_http_get(url,
                             DEFAULT_SEARCH_TIMEOUT_MS,
                             "application/json",
                             &body,
                             &body_len,
                             &http_code,
                             cancel_token) != 0 ||
        !body || http_code != 200) {
        free(body);
        return NULL;
    }
    csilk_json_t* doc = csilk_json_parse(body);
    free(body);
    const csilk_json_t* arr = doc ? csilk_json_get_array(doc, "results") : NULL;
    if (!arr || !csilk_json_is_array(arr)) {
        csilk_json_free(doc);
        return NULL;
    }
    csilk_json_t* out = csilk_json_array();
    size_t        n = csilk_json_array_size(arr);
    for (size_t i = 0; i < n && csilk_json_array_size(out) < num_results; i++) {
        const csilk_json_t* it = csilk_json_array_get(arr, i);
        const char* title = it ? csilk_json_get_string(it, "title") : NULL;
        const char* u = it ? csilk_json_get_string(it, "url") : NULL;
        const char* sn = it ? csilk_json_get_string(it, "content") : NULL;
        if (title && u && u[0]) {
            csilk_json_t* r = csilk_json_object();
            csilk_json_add_string(r, "title", title);
            csilk_json_add_string(r, "url", u);
            csilk_json_add_string(r, "snippet", sn ? sn : "");
            csilk_json_array_append(out, r);
        }
    }
    csilk_json_free(doc);
    return out;
}

csilk_json_t*
pico_ws_search_via_brave(const char*          api_key,
                 const char*          encoded_q,
                 size_t               num_results,
                 const volatile bool* cancel_token)
{
    if (!api_key || !api_key[0] || !encoded_q) {
        return NULL;
    }
    char url[2048];
    if (snprintf(url,
                 sizeof(url),
                 "https://api.search.brave.com/res/v1/web/search?q=%s&count=%zu",
                 encoded_q,
                 num_results) >= (int)sizeof(url)) {
        return NULL;
    }
    char hdr[512];
    if (snprintf(hdr, sizeof(hdr), "X-Subscription-Token: %s", api_key) >= (int)sizeof(hdr)) {
        return NULL;
    }
    char*  body = NULL;
    size_t body_len = 0;
    long   http_code = 0;
    if (mf_web_curl_http_get_ex(url,
                                DEFAULT_SEARCH_TIMEOUT_MS,
                                "application/json",
                                hdr,
                                &body,
                                &body_len,
                                &http_code,
                                NULL,
                                0,
                                cancel_token) != 0 ||
        !body || http_code != 200) {
        free(body);
        return NULL;
    }
    csilk_json_t*       doc = csilk_json_parse(body);
    free(body);
    const csilk_json_t* web = doc ? csilk_json_get_object(doc, "web") : NULL;
    const csilk_json_t* arr = web ? csilk_json_get_array(web, "results") : NULL;
    if (!arr || !csilk_json_is_array(arr)) {
        csilk_json_free(doc);
        return NULL;
    }
    csilk_json_t* out = csilk_json_array();
    size_t        n = csilk_json_array_size(arr);
    for (size_t i = 0; i < n && csilk_json_array_size(out) < num_results; i++) {
        const csilk_json_t* it = csilk_json_array_get(arr, i);
        const char*         title = it ? csilk_json_get_string(it, "title") : NULL;
        const char*         u = it ? csilk_json_get_string(it, "url") : NULL;
        const char*         sn = it ? csilk_json_get_string(it, "description") : NULL;
        if (title && u && u[0]) {
            csilk_json_t* r = csilk_json_object();
            csilk_json_add_string(r, "title", title);
            csilk_json_add_string(r, "url", u);
            csilk_json_add_string(r, "snippet", sn ? sn : "");
            csilk_json_array_append(out, r);
        }
    }
    csilk_json_free(doc);
    return out;
}


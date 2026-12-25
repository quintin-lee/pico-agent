#include "services/ai/memory/qdrant_internal.h"
#include "services/ai/memory/vector_store.h"
#include "common/db.h"
#include "common/http_safety.h"
#include <curl/curl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    char   endpoint[512];
    char   collection[128];
    size_t dim;
    time_t checked_at;
} qdrant_col_cache_t;

static qdrant_col_cache_t s_col_cache = {0};
static pthread_mutex_t    s_col_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local CURL* tl_qdrant_curl = NULL;
/* Thread-local abort flag with optional per-worker shared flag binding so memory_sync shutdown
 * never poisons Qdrant requests on unrelated foreground threads. */
static _Thread_local atomic_bool        tl_qd_abort = false;
static _Thread_local const atomic_bool* tl_qd_abort_ptr = NULL;

int
mf_qdrant_thread_abort_set(bool abort_requested)
{
    atomic_store_explicit(&tl_qd_abort, abort_requested, memory_order_release);
    return abort_requested ? 1 : 0;
}

void
mf_qdrant_thread_abort_bind(const atomic_bool* flag)
{
    tl_qd_abort_ptr = flag;
}

void
mf_vector_store_thread_curl_init(void)
{
    if (!tl_qdrant_curl) {
        tl_qdrant_curl = curl_easy_init();
    }
}

void
mf_vector_store_thread_curl_cleanup(void)
{
    if (tl_qdrant_curl) {
        curl_easy_cleanup(tl_qdrant_curl);
        tl_qdrant_curl = NULL;
    }
}

void
qdrant_set_err(char* buf, size_t sz, const char* msg)
{
    if (buf && sz > 0) {
        snprintf(buf, sz, "%s", msg ? msg : "vector store error");
    }
}

const char*
qdrant_eff_collection(const ai_vector_config_t* cfg)
{
    return (cfg && cfg->collection[0]) ? cfg->collection : "pico_agent_memories";
}

int
qdrant_http_req(const ai_vector_config_t* cfg,
                const char*               method,
                const char*               path,
                const char*               body_json,
                long                      timeout_ms,
                long*                     out_http_code,
                char**                    out_resp,
                char*                     err_buf,
                size_t                    err_sz)
{
    if (out_http_code) {
        *out_http_code = 0;
    }
    if (out_resp) {
        *out_resp = NULL;
    }
    if (!cfg || !cfg->endpoint[0] || !path) {
        qdrant_set_err(err_buf, err_sz, "qdrant endpoint not configured");
        return -1;
    }

    char base[512];
    snprintf(base, sizeof(base), "%s", cfg->endpoint);
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') {
        base[--blen] = '\0';
    }
    char url[768];
    snprintf(url, sizeof(url), "%s%s", base, path);

    char resolve_entry[320] = {0};
    if (mf_http_validate_and_resolve_url(
            url, sizeof(url), true, false, resolve_entry, sizeof(resolve_entry)) != 0) {
        qdrant_set_err(err_buf, err_sz, "qdrant URL blocked by SSRF policy");
        return -1;
    }

    bool  own_curl = false;
    CURL* curl = tl_qdrant_curl;
    if (curl) {
        curl_easy_reset(curl);
    } else {
        curl = curl_easy_init();
        own_curl = true;
    }
    if (!curl) {
        qdrant_set_err(err_buf, err_sz, "curl_easy_init failed");
        return -1;
    }

    struct curl_slist* headers = curl_slist_append(NULL, "Content-Type: application/json");
    if (cfg->api_key[0]) {
        char key_hdr[600];
        snprintf(key_hdr, sizeof(key_hdr), "api-key: %s", cfg->api_key);
        headers = curl_slist_append(headers, key_hdr);
        explicit_bzero(key_hdr, sizeof(key_hdr));
    }

    mf_curl_buf_t      resp_buf = {.data = NULL, .size = 0, .cap = 0, .max_bytes = MF_CURL_MAX_4MB};
    struct curl_slist* resolve_list = mf_http_curl_apply_security(curl, resolve_entry, NULL, false);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    if (body_json) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_json);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(body_json));
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, mf_curl_bounded_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp_buf);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 1500L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms > 0 ? timeout_ms : 2500L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, mf_curl_abort_xferinfo_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA,
                     (void*)(tl_qd_abort_ptr ? tl_qd_abort_ptr : &tl_qd_abort));

    CURLcode crc = curl_easy_perform(curl);
    long     code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (out_http_code) {
        *out_http_code = code;
    }

    if (resolve_list) {
        curl_slist_free_all(resolve_list);
    }
    curl_slist_free_all(headers);
    if (own_curl) {
        curl_easy_cleanup(curl);
    } else {
        curl_easy_reset(curl);
    }

    if (crc != CURLE_OK || resp_buf.overflow) {
        if (err_buf && err_sz > 0) {
            snprintf(err_buf,
                     err_sz,
                     "qdrant request error: %s",
                     resp_buf.overflow ? "response too large" : curl_easy_strerror(crc));
        }
        free(resp_buf.data);
        return -1;
    }
    if (out_resp) {
        *out_resp = resp_buf.data;
    } else {
        free(resp_buf.data);
    }
    return 0;
}

size_t
qdrant_parse_collection_dim(const char* resp)
{
    if (!resp || !resp[0]) {
        return 0;
    }
    csilk_json_t* rjson = csilk_json_parse(resp);
    if (!rjson) {
        return 0;
    }
    size_t              dim = 0;
    const csilk_json_t* res = csilk_json_get(rjson, "result");
    const csilk_json_t* cfg = res ? csilk_json_get(res, "config") : NULL;
    const csilk_json_t* params = cfg ? csilk_json_get(cfg, "params") : NULL;
    const csilk_json_t* vecs = params ? csilk_json_get(params, "vectors") : NULL;
    const csilk_json_t* sz_node = vecs ? csilk_json_get(vecs, "size") : NULL;
    if (sz_node && csilk_json_is_number(sz_node)) {
        double v = csilk_json_number_value(sz_node);
        if (v > 0.0) {
            dim = (size_t)v;
        }
    } else if (vecs) {
        int64_t iv = db_get_int(vecs, "size");
        if (iv > 0) {
            dim = (size_t)iv;
        }
    }
    csilk_json_free(rjson);
    return dim;
}

void
qdrant_col_cache_store(const ai_vector_config_t* cfg, const char* col, size_t dim)
{
    if (!cfg || !col || dim == 0) {
        return;
    }
    pthread_mutex_lock(&s_col_cache_lock);
    snprintf(s_col_cache.endpoint, sizeof(s_col_cache.endpoint), "%s", cfg->endpoint);
    snprintf(s_col_cache.collection, sizeof(s_col_cache.collection), "%s", col);
    s_col_cache.dim = dim;
    s_col_cache.checked_at = time(NULL);
    pthread_mutex_unlock(&s_col_cache_lock);
}

bool
qdrant_col_cache_lookup(const ai_vector_config_t* cfg, const char* col, size_t* out_dim)
{
    if (!cfg || !col || !out_dim) {
        return false;
    }
    bool   hit = false;
    time_t now = time(NULL);
    pthread_mutex_lock(&s_col_cache_lock);
    if (s_col_cache.dim > 0 && (now - s_col_cache.checked_at) < 300 &&
        strcmp(s_col_cache.endpoint, cfg->endpoint) == 0 &&
        strcmp(s_col_cache.collection, col) == 0) {
        *out_dim = s_col_cache.dim;
        hit = true;
    }
    pthread_mutex_unlock(&s_col_cache_lock);
    return hit;
}

void
qdrant_col_cache_invalidate(const ai_vector_config_t* cfg, const char* col)
{
    pthread_mutex_lock(&s_col_cache_lock);
    if (!cfg || !col ||
        (strcmp(s_col_cache.endpoint, cfg->endpoint) == 0 &&
         strcmp(s_col_cache.collection, col) == 0)) {
        memset(&s_col_cache, 0, sizeof(s_col_cache));
    }
    pthread_mutex_unlock(&s_col_cache_lock);
}

csilk_json_t*
qdrant_float_vec_to_json(const float* vec, size_t dim)
{
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < dim; i++) {
        csilk_json_array_append(arr, csilk_json_number((double)vec[i]));
    }
    return arr;
}

void
qdrant_append_match_int(csilk_json_t* arr, const char* key, int64_t val)
{
    csilk_json_t* c = csilk_json_object();
    csilk_json_t* m = csilk_json_object();
    csilk_json_add_int(m, "value", val);
    csilk_json_add_string(c, "key", key);
    csilk_json_add_object(c, "match", m);
    csilk_json_array_append(arr, c);
}

void
qdrant_append_match_str(csilk_json_t* arr, const char* key, const char* val)
{
    csilk_json_t* c = csilk_json_object();
    csilk_json_t* m = csilk_json_object();
    csilk_json_add_string(m, "value", val);
    csilk_json_add_string(c, "key", key);
    csilk_json_add_object(c, "match", m);
    csilk_json_array_append(arr, c);
}

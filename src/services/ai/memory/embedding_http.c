#include "services/ai/memory/embedding_client.h"
#include "services/ai/memory/embedding_cache.h"
#include "services/ai/memory/embedding_internal.h"
#include "common/http_safety.h"
#include "services/ai/model/provider.h"
#include "csilk/csilk.h"
#include <curl/curl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static ai_embedding_test_fn_t s_test_fn = NULL;
static void*                  s_test_ud = NULL;
static _Thread_local CURL*    tl_emb_curl = NULL;

/* Thread-local abort switch with optional per-worker shared flag binding so shutting down
 * memory_sync never poisons embedding requests running on foreground threads. */
static _Thread_local atomic_bool        tl_emb_abort = false;
static _Thread_local const atomic_bool* tl_emb_abort_ptr = NULL;

void
ai_embedding_abort_set(bool abort_requested)
{
    atomic_store_explicit(&tl_emb_abort, abort_requested, memory_order_release);
}

void
ai_embedding_abort_bind(const atomic_bool* flag)
{
    tl_emb_abort_ptr = flag;
}

bool
ai_embedding_abort_get(void)
{
    const atomic_bool* f = tl_emb_abort_ptr ? tl_emb_abort_ptr : &tl_emb_abort;
    return atomic_load_explicit(f, memory_order_acquire);
}

void
ai_embedding_thread_curl_init(void)
{
    if (!tl_emb_curl) {
        tl_emb_curl = curl_easy_init();
    }
}

void
ai_embedding_thread_curl_cleanup(void)
{
    if (tl_emb_curl) {
        curl_easy_cleanup(tl_emb_curl);
        tl_emb_curl = NULL;
    }
}

void
ai_embedding_set_test_fn(ai_embedding_test_fn_t fn, void* user_data)
{
    s_test_fn = fn;
    s_test_ud = user_data;
    ai_embedding_cache_reset();
}

static int
perform_embedding_http(const ai_embedding_endpoint_t* ep,
                       const char*                    req_json,
                       size_t                         req_len,
                       int                            timeout_ms,
                       csilk_json_t**                 out_root,
                       char*                          err_buf,
                       size_t                         err_sz)
{
    *out_root = NULL;
    if (!ep || !ep->configured) {
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "embedding endpoint not configured");
        }
        return -1;
    }
    if (!ai_embedding_cb_allow(ep)) {
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "embedding circuit breaker open");
        }
        return -1;
    }

    char url[640];
    ai_embedding_build_url(ep->base_url, url, sizeof(url));
    if (!url[0]) {
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "embedding base URL empty");
        }
        return -1;
    }

    const char* env_proxy = NULL;
    if (!ep->is_local) {
        env_proxy = getenv("https_proxy");
        if (!env_proxy || !env_proxy[0]) {
            env_proxy = getenv("HTTPS_PROXY");
        }
        if (!env_proxy || !env_proxy[0]) {
            env_proxy = getenv("http_proxy");
        }
        if (!env_proxy || !env_proxy[0]) {
            env_proxy = getenv("HTTP_PROXY");
        }
    }
    bool        has_proxy = (env_proxy && env_proxy[0]);
    const char* eff_drv =
        ep->driver[0] ? ep->driver : ai_model_resolve_driver(ep->provider_id, ep->base_url);
    bool allow_local = ep->is_local || ai_provider_allow_local(eff_drv);
    char resolve_entry[320] = {0};
    if (mf_http_validate_and_resolve_url(
            url, sizeof(url), allow_local, has_proxy, resolve_entry, sizeof(resolve_entry)) != 0) {
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "embedding URL blocked by SSRF policy");
        }
        return -1;
    }

    bool  own_curl = false;
    CURL* curl = tl_emb_curl;
    if (curl) {
        curl_easy_reset(curl);
    } else {
        curl = curl_easy_init();
        own_curl = true;
    }
    if (!curl) {
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "curl_easy_init failed");
        }
        return -1;
    }

    struct curl_slist* headers = curl_slist_append(NULL, "Content-Type: application/json");
    if (ep->api_key[0]) {
        char auth_hdr[600];
        snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s", ep->api_key);
        headers = curl_slist_append(headers, auth_hdr);
        explicit_bzero(auth_hdr, sizeof(auth_hdr));
    }

    mf_curl_buf_t      resp_buf = {.data = NULL, .size = 0, .cap = 0, .max_bytes = MF_CURL_MAX_4MB};
    struct curl_slist* resolve_list =
        mf_http_curl_apply_security(curl, resolve_entry, env_proxy, false);
    long total_ms = timeout_ms > 0 ? (long)timeout_ms : 10000L;
    long conn_ms = total_ms < 5000L ? total_ms : 5000L;
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req_json);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)req_len);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, mf_curl_bounded_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp_buf);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, conn_ms);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, total_ms);

    /* Progress callback must explicitly turn off NOPROGRESS, working together with the cross-thread atomic abort flag for immediate shutdown interruption */
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, mf_curl_abort_xferinfo_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA,
                     (void*)(tl_emb_abort_ptr ? tl_emb_abort_ptr : &tl_emb_abort));

    CURLcode crc = curl_easy_perform(curl);
    long     http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    if (resolve_list) {
        curl_slist_free_all(resolve_list);
    }
    curl_slist_free_all(headers);
    if (own_curl) {
        curl_easy_cleanup(curl);
    } else {
        curl_easy_reset(curl);
    }

    if (crc != CURLE_OK || resp_buf.overflow || http_code < 200 || http_code >= 300 ||
        !resp_buf.data) {
        char log_err[256] = {0};
        if (crc != CURLE_OK) {
            snprintf(log_err, sizeof(log_err), "embedding curl error: %s", curl_easy_strerror(crc));
        } else if (resp_buf.overflow) {
            snprintf(log_err, sizeof(log_err), "embedding response exceeded limit");
        } else {
            ai_embedding_format_http_error(http_code, resp_buf.data, log_err, sizeof(log_err));
        }
        CSILK_LOG_W("ai_embedding: POST %s model=%s timeout=%ldms failed (%s)",
                    url,
                    ep->model,
                    total_ms,
                    log_err);
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "%s", log_err);
        }
        free(resp_buf.data);
        ai_embedding_cb_record_failure(ep);
        return -1;
    }

    csilk_json_t* root = csilk_json_parse(resp_buf.data);
    free(resp_buf.data);
    if (!root) {
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "invalid embedding JSON response");
        }
        ai_embedding_cb_record_failure(ep);
        return -1;
    }
    ai_embedding_cb_record_success(ep);
    *out_root = root;
    return 0;
}

static int
parse_embedding_array_item(const csilk_json_t* emb, float** out_vec, size_t* out_dim)
{
    if (!emb || !csilk_json_is_array(emb)) {
        return -1;
    }
    size_t dim = csilk_json_array_size(emb);
    if (dim == 0 || dim > 8192) {
        return -1;
    }
    float* vec = (float*)calloc(dim, sizeof(float));
    if (!vec) {
        return -1;
    }
    for (size_t i = 0; i < dim; i++) {
        vec[i] = (float)csilk_json_number_value(csilk_json_array_get(emb, i));
    }
    *out_vec = vec;
    *out_dim = dim;
    return 0;
}

int
ai_embedding_generate_ex(const ai_embedding_endpoint_t* ep,
                         const char*                    text,
                         const char*                    input_type,
                         int                            timeout_ms,
                         float**                        out_vec,
                         size_t*                        out_dim,
                         char*                          err_buf,
                         size_t                         err_sz)
{
    if (out_vec) {
        *out_vec = NULL;
    }
    if (out_dim) {
        *out_dim = 0;
    }
    if (err_buf && err_sz > 0) {
        err_buf[0] = '\0';
    }
    if (!text || !text[0] || !out_vec || !out_dim) {
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "invalid embedding arguments");
        }
        return -1;
    }

    if (s_test_fn) {
        int trc = s_test_fn(text, out_vec, out_dim, s_test_ud);
        if (trc != 0 && err_buf && err_sz > 0 && !err_buf[0]) {
            snprintf(err_buf, err_sz, "test embedding hook failed");
        }
        return trc;
    }

    bool is_query = (input_type && strcmp(input_type, "query") == 0);
    if (is_query && ai_embedding_cache_lookup(ep, input_type, text, out_vec, out_dim)) {
        return 0;
    }

    csilk_json_t* req = csilk_json_object();
    csilk_json_add_string(req, "model", ep ? ep->model : "");
    if (ep && ai_embedding_needs_nvidia_input_type(ep->base_url, ep->model)) {
        csilk_json_t* inp = csilk_json_array();
        csilk_json_array_append(inp, csilk_json_string_new(text));
        csilk_json_add_array(req, "input", inp);
        csilk_json_add_string(
            req, "input_type", (input_type && input_type[0]) ? input_type : "passage");
        csilk_json_add_string(req, "encoding_format", "float");
        csilk_json_add_string(req, "truncate", "END");
    } else {
        csilk_json_add_string(req, "input", text);
    }
    size_t req_len = 0;
    char*  req_json = csilk_json_serialize(req, &req_len);
    csilk_json_free(req);
    if (!req_json) {
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "failed to serialize embedding request");
        }
        return -1;
    }

    csilk_json_t* root = NULL;
    int           hrc = perform_embedding_http(ep, req_json, req_len, timeout_ms, &root, err_buf, err_sz);
    free(req_json);
    if (hrc != 0 || !root) {
        return -1;
    }

    const csilk_json_t* data = csilk_json_get(root, "data");
    const csilk_json_t* emb = NULL;
    if (data && csilk_json_is_array(data) && csilk_json_array_size(data) > 0) {
        const csilk_json_t* first = csilk_json_array_get(data, 0);
        emb = first ? csilk_json_get(first, "embedding") : NULL;
    }
    float* vec = NULL;
    size_t dim = 0;
    int    prc = parse_embedding_array_item(emb, &vec, &dim);
    csilk_json_free(root);
    if (prc != 0 || !vec) {
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "embedding vector missing or invalid in response");
        }
        return -1;
    }

    if (is_query) {
        ai_embedding_cache_store(ep, input_type, text, vec, dim);
    }
    *out_vec = vec;
    *out_dim = dim;
    return 0;
}

int
ai_embedding_generate_batch(const ai_embedding_endpoint_t* ep,
                            const char* const*             texts,
                            size_t                         count,
                            const char*                    input_type,
                            int                            timeout_ms,
                            float***                       out_vecs,
                            size_t*                        out_dim,
                            char*                          err_buf,
                            size_t                         err_sz)
{
    if (out_vecs) {
        *out_vecs = NULL;
    }
    if (out_dim) {
        *out_dim = 0;
    }
    if (err_buf && err_sz > 0) {
        err_buf[0] = '\0';
    }
    if (!texts || count == 0 || !out_vecs || !out_dim) {
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "invalid batch embedding arguments");
        }
        return -1;
    }

    float** vecs = (float**)calloc(count, sizeof(float*));
    if (!vecs) {
        return -1;
    }

    if (s_test_fn) {
        size_t common_dim = 0;
        for (size_t i = 0; i < count; i++) {
            size_t d = 0;
            if (!texts[i] || !texts[i][0] ||
                s_test_fn(texts[i], &vecs[i], &d, s_test_ud) != 0 || !vecs[i] || d == 0 ||
                (common_dim > 0 && d != common_dim)) {
                for (size_t j = 0; j < count; j++) {
                    free(vecs[j]);
                }
                free(vecs);
                if (err_buf && err_sz > 0 && !err_buf[0]) {
                    snprintf(err_buf, err_sz, "test batch embedding hook failed");
                }
                return -1;
            }
            common_dim = d;
        }
        *out_vecs = vecs;
        *out_dim = common_dim;
        return 0;
    }

    csilk_json_t* req = csilk_json_object();
    csilk_json_add_string(req, "model", ep ? ep->model : "");
    csilk_json_t* inp = csilk_json_array();
    for (size_t i = 0; i < count; i++) {
        csilk_json_array_append(inp, csilk_json_string_new(texts[i] ? texts[i] : ""));
    }
    csilk_json_add_array(req, "input", inp);
    if (ep && ai_embedding_needs_nvidia_input_type(ep->base_url, ep->model)) {
        csilk_json_add_string(
            req, "input_type", (input_type && input_type[0]) ? input_type : "passage");
        csilk_json_add_string(req, "encoding_format", "float");
        csilk_json_add_string(req, "truncate", "END");
    }
    size_t req_len = 0;
    char*  req_json = csilk_json_serialize(req, &req_len);
    csilk_json_free(req);
    if (!req_json) {
        free(vecs);
        return -1;
    }

    csilk_json_t* root = NULL;
    int           hrc = perform_embedding_http(ep, req_json, req_len, timeout_ms, &root, err_buf, err_sz);
    free(req_json);
    if (hrc != 0 || !root) {
        free(vecs);
        return -1;
    }

    const csilk_json_t* data = csilk_json_get(root, "data");
    size_t              common_dim = 0;
    bool                ok = (data && csilk_json_is_array(data) && csilk_json_array_size(data) == count);
    if (ok) {
        for (size_t i = 0; i < count; i++) {
            const csilk_json_t* item = csilk_json_array_get(data, i);
            const csilk_json_t* idx_node = item ? csilk_json_get(item, "index") : NULL;
            size_t              slot = i;
            if (idx_node && csilk_json_is_number(idx_node)) {
                int64_t iv = (int64_t)csilk_json_number_value(idx_node);
                if (iv >= 0 && (size_t)iv < count) {
                    slot = (size_t)iv;
                }
            }
            const csilk_json_t* emb = item ? csilk_json_get(item, "embedding") : NULL;
            size_t              d = 0;
            if (vecs[slot] || parse_embedding_array_item(emb, &vecs[slot], &d) != 0 ||
                (common_dim > 0 && d != common_dim)) {
                ok = false;
                break;
            }
            common_dim = d;
        }
    }
    csilk_json_free(root);

    if (!ok || common_dim == 0) {
        for (size_t i = 0; i < count; i++) {
            free(vecs[i]);
        }
        free(vecs);
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "batch embedding response invalid");
        }
        return -1;
    }

    *out_vecs = vecs;
    *out_dim = common_dim;
    return 0;
}

int
ai_embedding_generate(const ai_embedding_endpoint_t* ep,
                      const char*                    text,
                      int                            timeout_ms,
                      float**                        out_vec,
                      size_t*                        out_dim,
                      char*                          err_buf,
                      size_t                         err_sz)
{
    return ai_embedding_generate_ex(
        ep, text, "passage", timeout_ms, out_vec, out_dim, err_buf, err_sz);
}

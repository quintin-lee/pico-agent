#include "services/ai/memory/vector_store.h"
#include "common/db.h"
#include "services/ai/memory/qdrant_internal.h"
#include "services/ai/memory/qdrant_search_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const mf_vector_store_ops_t* s_mock_ops = NULL;

void
mf_vector_store_set_mock(const mf_vector_store_ops_t* mock_ops)
{
    s_mock_ops = mock_ops;
}

bool
mf_vector_store_is_enabled(const ai_vector_config_t* cfg)
{
    if (!cfg) {
        return false;
    }
    return strcmp(cfg->driver, "qdrant") == 0 && cfg->endpoint[0] != '\0';
}

static int
qdrant_health_check(const ai_vector_config_t* cfg, char* err_buf, size_t err_sz)
{
    long  code = 0;
    char* resp = NULL;
    if (qdrant_http_req(cfg, "GET", "/healthz", NULL, 1500, &code, &resp, err_buf, err_sz) != 0) {
        return -1;
    }
    free(resp);
    if (code < 200 || code >= 300) {
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "qdrant /healthz returned HTTP %ld", code);
        }
        return -1;
    }
    return 0;
}

static void
qdrant_create_payload_index(const ai_vector_config_t* cfg,
                            const char*               col,
                            const char*               field_name,
                            const char*               schema_type)
{
    char path[256];
    snprintf(path, sizeof(path), "/collections/%s/index", col);
    csilk_json_t* body = csilk_json_object();
    csilk_json_add_string(body, "field_name", field_name);
    csilk_json_add_string(body, "field_schema", schema_type);
    size_t slen = 0;
    char*  s = csilk_json_serialize(body, &slen);
    csilk_json_free(body);
    if (s) {
        long  code = 0;
        char* resp = NULL;
        (void)qdrant_http_req(cfg, "PUT", path, s, 2000, &code, &resp, NULL, 0);
        free(resp);
        free(s);
    }
}

static int
qdrant_get_collection_dim(const ai_vector_config_t* cfg,
                          size_t*                   out_dim,
                          char*                     err_buf,
                          size_t                    err_sz)
{
    if (out_dim) {
        *out_dim = 0;
    }
    if (!cfg || !out_dim) {
        return -1;
    }
    const char* col = qdrant_eff_collection(cfg);
    size_t      cdim = 0;
    if (qdrant_col_cache_lookup(cfg, col, &cdim)) {
        *out_dim = cdim;
        return 0;
    }
    char path[256];
    snprintf(path, sizeof(path), "/collections/%s", col);
    long  code = 0;
    char* resp = NULL;
    if (qdrant_http_req(cfg, "GET", path, NULL, 2000, &code, &resp, err_buf, err_sz) != 0) {
        return -1;
    }
    if (code == 404) {
        free(resp);
        *out_dim = 0;
        return 0;
    }
    if (code < 200 || code >= 300) {
        free(resp);
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "qdrant get collection HTTP %ld", code);
        }
        return -1;
    }
    size_t dim = qdrant_parse_collection_dim(resp);
    free(resp);
    if (dim > 0) {
        qdrant_col_cache_store(cfg, col, dim);
    }
    *out_dim = dim;
    return 0;
}

static int
qdrant_ensure_collection(const ai_vector_config_t* cfg, size_t dim, char* err_buf, size_t err_sz)
{
    if (!cfg || dim == 0) {
        qdrant_set_err(err_buf, err_sz, "invalid collection dimension");
        return -1;
    }
    const char* col = qdrant_eff_collection(cfg);
    size_t      cached_dim = 0;
    if (qdrant_col_cache_lookup(cfg, col, &cached_dim)) {
        if (cached_dim == dim) {
            return 0;
        }
        if (err_buf && err_sz > 0) {
            snprintf(err_buf,
                     err_sz,
                     "qdrant collection dimension mismatch (collection=%zu, embedding=%zu)",
                     cached_dim,
                     dim);
        }
        return -1;
    }

    char path[256];
    snprintf(path, sizeof(path), "/collections/%s", col);

    long  code = 0;
    char* resp = NULL;
    if (qdrant_http_req(cfg, "GET", path, NULL, 2000, &code, &resp, err_buf, err_sz) != 0) {
        return -1;
    }
    if (code >= 200 && code < 300) {
        size_t existing_dim = qdrant_parse_collection_dim(resp);
        free(resp);
        if (existing_dim > 0) {
            qdrant_col_cache_store(cfg, col, existing_dim);
            if (existing_dim != dim) {
                if (err_buf && err_sz > 0) {
                    snprintf(
                        err_buf,
                        err_sz,
                        "qdrant collection dimension mismatch (collection=%zu, embedding=%zu)",
                        existing_dim,
                        dim);
                }
                return -1;
            }
        }
        return 0;
    }
    free(resp);

    csilk_json_t* req = csilk_json_object();
    csilk_json_t* vecs = csilk_json_object();
    csilk_json_add_int(vecs, "size", (int64_t)dim);
    csilk_json_add_string(vecs, "distance", "Cosine");
    csilk_json_add_object(req, "vectors", vecs);
    size_t slen = 0;
    char*  s = csilk_json_serialize(req, &slen);
    csilk_json_free(req);
    if (!s) {
        return -1;
    }

    code = 0;
    resp = NULL;
    int rc = qdrant_http_req(cfg, "PUT", path, s, 3000, &code, &resp, err_buf, err_sz);
    free(s);
    free(resp);
    if (rc != 0 || code < 200 || code >= 300) {
        if (rc == 0 && err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "qdrant create collection failed HTTP %ld", code);
        }
        return -1;
    }

    qdrant_create_payload_index(cfg, col, "user_id", "integer");
    qdrant_create_payload_index(cfg, col, "ledger_id", "integer");
    qdrant_create_payload_index(cfg, col, "status", "keyword");
    qdrant_create_payload_index(cfg, col, "kind", "keyword");
    qdrant_create_payload_index(cfg, col, "expires_ts", "integer");
    qdrant_create_payload_index(cfg, col, "doc_type", "keyword");
    qdrant_create_payload_index(cfg, col, "session_id", "integer");
    qdrant_col_cache_store(cfg, col, dim);
    return 0;
}

static int
qdrant_upsert_points_batch(const ai_vector_config_t*  cfg,
                           const int64_t*             point_ids,
                           const float* const*        vecs,
                           size_t                     count,
                           size_t                     dim,
                           const csilk_json_t* const* payloads,
                           char*                      err_buf,
                           size_t                     err_sz)
{
    if (!cfg || !point_ids || !vecs || count == 0 || dim == 0) {
        qdrant_set_err(err_buf, err_sz, "invalid batch upsert arguments");
        return -1;
    }
    if (qdrant_ensure_collection(cfg, dim, err_buf, err_sz) != 0) {
        return -1;
    }

    csilk_json_t* root = csilk_json_object();
    csilk_json_t* pts = csilk_json_array();
    for (size_t i = 0; i < count; i++) {
        if (point_ids[i] <= 0 || !vecs[i]) {
            continue;
        }
        csilk_json_t* pt = csilk_json_object();
        csilk_json_add_int(pt, "id", point_ids[i]);
        csilk_json_add_array(pt, "vector", qdrant_float_vec_to_json(vecs[i], dim));
        if (payloads && payloads[i]) {
            csilk_json_add_object(pt, "payload", csilk_json_copy(payloads[i]));
        }
        csilk_json_array_append(pts, pt);
    }
    if (csilk_json_array_size(pts) == 0) {
        csilk_json_free(pts);
        csilk_json_free(root);
        qdrant_set_err(err_buf, err_sz, "empty batch upsert points");
        return -1;
    }
    csilk_json_add_array(root, "points", pts);

    size_t slen = 0;
    char*  s = csilk_json_serialize(root, &slen);
    csilk_json_free(root);
    if (!s) {
        return -1;
    }

    char path[256];
    snprintf(path, sizeof(path), "/collections/%s/points?wait=true", qdrant_eff_collection(cfg));
    long  code = 0;
    char* resp = NULL;
    int   rc = qdrant_http_req(cfg, "PUT", path, s, 5000, &code, &resp, err_buf, err_sz);
    free(s);
    free(resp);
    if (rc != 0 || code < 200 || code >= 300) {
        if (rc == 0 && err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "qdrant upsert HTTP %ld", code);
        }
        return -1;
    }
    return 0;
}

static int
qdrant_upsert_point(const ai_vector_config_t* cfg,
                    int64_t                   point_id,
                    const float*              vec,
                    size_t                    dim,
                    const csilk_json_t*       payload,
                    char*                     err_buf,
                    size_t                    err_sz)
{
    if (point_id <= 0 || !vec || dim == 0) {
        qdrant_set_err(err_buf, err_sz, "invalid upsert arguments");
        return -1;
    }
    const float*        vecs[1] = {vec};
    const csilk_json_t* pls[1] = {payload};
    return qdrant_upsert_points_batch(cfg, &point_id, vecs, 1, dim, pls, err_buf, err_sz);
}

static int
qdrant_post_delete_body(const ai_vector_config_t* cfg,
                        csilk_json_t*             root,
                        long                      timeout_ms,
                        const char*               err_tag,
                        char*                     err_buf,
                        size_t                    err_sz)
{
    size_t slen = 0;
    char*  s = csilk_json_serialize(root, &slen);
    csilk_json_free(root);
    if (!s) {
        return -1;
    }
    char path[256];
    snprintf(
        path, sizeof(path), "/collections/%s/points/delete?wait=true", qdrant_eff_collection(cfg));
    long  code = 0;
    char* resp = NULL;
    int   rc = qdrant_http_req(cfg, "POST", path, s, timeout_ms, &code, &resp, err_buf, err_sz);
    free(s);
    free(resp);
    if (rc != 0) {
        return -1;
    }
    if (code == 404) {
        return 0;
    }
    if (code < 200 || code >= 300) {
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "%s HTTP %ld", err_tag, code);
        }
        return -1;
    }
    return 0;
}

static int
qdrant_delete_point(const ai_vector_config_t* cfg, int64_t point_id, char* err_buf, size_t err_sz)
{
    if (!cfg || point_id <= 0) {
        return -1;
    }
    csilk_json_t* root = csilk_json_object();
    csilk_json_t* pts = csilk_json_array();
    csilk_json_array_append(pts, csilk_json_int(point_id));
    csilk_json_add_array(root, "points", pts);
    return qdrant_post_delete_body(cfg, root, 2500, "qdrant delete", err_buf, err_sz);
}

static int
qdrant_delete_by_user(const ai_vector_config_t* cfg,
                      int64_t                   user_id,
                      char*                     err_buf,
                      size_t                    err_sz)
{
    if (!cfg || user_id <= 0) {
        return -1;
    }
    csilk_json_t* root = csilk_json_object();
    csilk_json_t* filter = csilk_json_object();
    csilk_json_t* must = csilk_json_array();
    qdrant_append_match_int(must, "user_id", user_id);
    csilk_json_add_array(filter, "must", must);
    csilk_json_add_object(root, "filter", filter);
    return qdrant_post_delete_body(cfg, root, 3000, "qdrant delete_by_user", err_buf, err_sz);
}

static int
qdrant_delete_collection(const ai_vector_config_t* cfg, char* err_buf, size_t err_sz)
{
    if (!cfg || !cfg->endpoint[0]) {
        qdrant_set_err(err_buf, err_sz, "qdrant endpoint not configured");
        return -1;
    }
    const char* col = qdrant_eff_collection(cfg);
    char        path[256];
    snprintf(path, sizeof(path), "/collections/%s", col);
    long  code = 0;
    char* resp = NULL;
    int   rc = qdrant_http_req(cfg, "DELETE", path, NULL, 3000, &code, &resp, err_buf, err_sz);
    free(resp);
    qdrant_col_cache_invalidate(cfg, col);
    if (rc != 0) {
        return -1;
    }
    if (code == 404 || (code >= 200 && code < 300)) {
        return 0;
    }
    if (err_buf && err_sz > 0) {
        snprintf(err_buf, err_sz, "qdrant delete collection HTTP %ld", code);
    }
    return -1;
}

static const mf_vector_store_ops_t s_qdrant_ops = {
    .health_check = qdrant_health_check,
    .ensure_collection = qdrant_ensure_collection,
    .upsert_point = qdrant_upsert_point,
    .delete_point = qdrant_delete_point,
    .delete_by_user = qdrant_delete_by_user,
    .search_filtered = qdrant_search_filtered,
    .get_collection_dim = qdrant_get_collection_dim,
    .upsert_points_batch = qdrant_upsert_points_batch,
    .delete_collection = qdrant_delete_collection,
    .search_sessions = qdrant_search_sessions,
};

static const mf_vector_store_ops_t*
active_ops(const ai_vector_config_t* cfg)
{
    if (s_mock_ops) {
        return s_mock_ops;
    }
    if (mf_vector_store_is_enabled(cfg)) {
        return &s_qdrant_ops;
    }
    return NULL;
}

#define VEC_DISPATCH(ops, field, err_buf, err_sz) \
    const mf_vector_store_ops_t* ops = active_ops(cfg); \
    if (!ops || !ops->field) {                          \
        qdrant_set_err(err_buf, err_sz, "vector store not enabled"); \
        return -1;                                      \
    }

int mf_vector_store_health_check(const ai_vector_config_t* cfg, char* err_buf, size_t err_sz) {
    VEC_DISPATCH(ops, health_check, err_buf, err_sz);
    return ops->health_check(cfg, err_buf, err_sz);
}

int mf_vector_store_ensure_collection(const ai_vector_config_t* cfg, size_t dim, char* err_buf, size_t err_sz) {
    VEC_DISPATCH(ops, ensure_collection, err_buf, err_sz);
    return ops->ensure_collection(cfg, dim, err_buf, err_sz);
}

int mf_vector_store_upsert_point(const ai_vector_config_t* cfg, int64_t point_id, const float* vec, size_t dim,
                                 const csilk_json_t* payload, char* err_buf, size_t err_sz) {
    VEC_DISPATCH(ops, upsert_point, err_buf, err_sz);
    return ops->upsert_point(cfg, point_id, vec, dim, payload, err_buf, err_sz);
}

int mf_vector_store_delete_point(const ai_vector_config_t* cfg, int64_t point_id, char* err_buf, size_t err_sz) {
    VEC_DISPATCH(ops, delete_point, err_buf, err_sz);
    return ops->delete_point(cfg, point_id, err_buf, err_sz);
}

int mf_vector_store_delete_by_user(const ai_vector_config_t* cfg, int64_t user_id, char* err_buf, size_t err_sz) {
    VEC_DISPATCH(ops, delete_by_user, err_buf, err_sz);
    return ops->delete_by_user(cfg, user_id, err_buf, err_sz);
}

int mf_vector_store_search_filtered(const ai_vector_config_t* cfg, const float* vec, size_t dim, int64_t user_id,
                                    int64_t ledger_id, int limit, float min_score, mf_vector_hit_t* out_hits,
                                    size_t max_hits, size_t* out_count, char* err_buf, size_t err_sz) {
    VEC_DISPATCH(ops, search_filtered, err_buf, err_sz);
    return ops->search_filtered(
        cfg, vec, dim, user_id, ledger_id, limit, min_score, out_hits, max_hits, out_count, err_buf, err_sz);
}

int mf_vector_store_get_collection_dim(const ai_vector_config_t* cfg, size_t* out_dim, char* err_buf, size_t err_sz) {
    if (out_dim) *out_dim = 0;
    const mf_vector_store_ops_t* ops = active_ops(cfg);
    return (ops && ops->get_collection_dim) ? ops->get_collection_dim(cfg, out_dim, err_buf, err_sz) : 0;
}

int mf_vector_store_upsert_points_batch(const ai_vector_config_t* cfg, const int64_t* point_ids,
                                        const float* const* vecs, size_t count, size_t dim,
                                        const csilk_json_t* const* payloads, char* err_buf, size_t err_sz) {
    const mf_vector_store_ops_t* ops = active_ops(cfg);
    if (!ops) {
        qdrant_set_err(err_buf, err_sz, "vector store not enabled");
        return -1;
    }
    if (ops->upsert_points_batch) {
        return ops->upsert_points_batch(cfg, point_ids, vecs, count, dim, payloads, err_buf, err_sz);
    }
    if (!ops->upsert_point) {
        qdrant_set_err(err_buf, err_sz, "vector store upsert not supported");
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        if (ops->upsert_point(cfg, point_ids[i], vecs[i], dim, payloads ? payloads[i] : NULL, err_buf, err_sz) != 0) {
            return -1;
        }
    }
    return 0;
}

int mf_vector_store_delete_collection(const ai_vector_config_t* cfg, char* err_buf, size_t err_sz) {
    VEC_DISPATCH(ops, delete_collection, err_buf, err_sz);
    return ops->delete_collection(cfg, err_buf, err_sz);
}

int mf_vector_store_search_sessions(const ai_vector_config_t* cfg, const float* vec, size_t dim,
                                    int64_t user_id, int64_t exclude_session_id, int limit,
                                    float min_score, mf_vector_hit_t* out_hits, size_t max_hits,
                                    size_t* out_count, char* err_buf, size_t err_sz) {
    VEC_DISPATCH(ops, search_sessions, err_buf, err_sz);
    return ops->search_sessions(
        cfg, vec, dim, user_id, exclude_session_id, limit, min_score, out_hits, max_hits, out_count, err_buf, err_sz);
}

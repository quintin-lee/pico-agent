#include "services/ai/memory/qdrant_search_internal.h"
#include "common/db.h"
#include "services/ai/memory/qdrant_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int
qdrant_execute_search_query(const ai_vector_config_t* cfg,
                            csilk_json_t*             root,
                            mf_vector_hit_t*          out_hits,
                            size_t                    max_hits,
                            size_t*                   out_count,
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
    snprintf(path, sizeof(path), "/collections/%s/points/search", qdrant_eff_collection(cfg));
    long  code = 0;
    char* resp = NULL;
    int   rc = qdrant_http_req(cfg, "POST", path, s, 1500, &code, &resp, err_buf, err_sz);
    free(s);
    if (rc != 0) {
        free(resp);
        return -1;
    }
    if (code == 404) {
        free(resp);
        *out_count = 0;
        return 0;
    }
    if (code < 200 || code >= 300 || !resp) {
        free(resp);
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "qdrant search HTTP %ld", code);
        }
        return -1;
    }

    csilk_json_t* rjson = csilk_json_parse(resp);
    free(resp);
    if (!rjson) {
        qdrant_set_err(err_buf, err_sz, "invalid qdrant search JSON");
        return -1;
    }

    const csilk_json_t* arr = csilk_json_get(rjson, "result");
    size_t              cnt = 0;
    if (arr && csilk_json_is_array(arr)) {
        size_t n = csilk_json_array_size(arr);
        for (size_t i = 0; i < n && cnt < max_hits; i++) {
            const csilk_json_t* item = csilk_json_array_get(arr, i);
            if (!item) {
                continue;
            }
            const csilk_json_t* id_node = csilk_json_get(item, "id");
            int64_t             pid =
                (id_node && csilk_json_is_number(id_node))
                                ? (int64_t)csilk_json_number_value(id_node)
                                : db_get_int(item, "id");
            if (pid <= 0) {
                continue;
            }
            const csilk_json_t* sc_node = csilk_json_get(item, "score");
            float               score =
                (sc_node && csilk_json_is_number(sc_node)) ? (float)csilk_json_number_value(sc_node)
                                                           : 0.0f;
            memset(&out_hits[cnt], 0, sizeof(out_hits[cnt]));
            out_hits[cnt].id = pid;
            out_hits[cnt].score = score;

            const csilk_json_t* pl = csilk_json_get(item, "payload");
            if (pl && csilk_json_is_object(pl)) {
                const char* k = csilk_json_get_string(pl, "kind");
                const char* mk = csilk_json_get_string(pl, "memory_key");
                if (k) {
                    snprintf(out_hits[cnt].kind, sizeof(out_hits[cnt].kind), "%s", k);
                }
                if (mk) {
                    snprintf(
                        out_hits[cnt].memory_key, sizeof(out_hits[cnt].memory_key), "%s", mk);
                }
                out_hits[cnt].ledger_id = db_get_int(pl, "ledger_id");
                out_hits[cnt].session_id = db_get_int(pl, "session_id");
            }
            cnt++;
        }
    }
    csilk_json_free(rjson);
    *out_count = cnt;
    return 0;
}

int
qdrant_search_filtered(const ai_vector_config_t* cfg,
                       const float*              vec,
                       size_t                    dim,
                       int64_t                   user_id,
                       int64_t                   ledger_id,
                       int                       limit,
                       float                     min_score,
                       mf_vector_hit_t*          out_hits,
                       size_t                    max_hits,
                       size_t*                   out_count,
                       char*                     err_buf,
                       size_t                    err_sz)
{
    if (out_count) {
        *out_count = 0;
    }
    if (!cfg || !vec || dim == 0 || user_id <= 0 || !out_hits || max_hits == 0 || !out_count) {
        qdrant_set_err(err_buf, err_sz, "invalid search arguments");
        return -1;
    }
    if (limit <= 0) {
        limit = (int)max_hits;
    }
    if ((size_t)limit > max_hits) {
        limit = (int)max_hits;
    }

    csilk_json_t* root = csilk_json_object();
    csilk_json_add_array(root, "vector", qdrant_float_vec_to_json(vec, dim));
    csilk_json_add_int(root, "limit", limit);
    csilk_json_add_bool(root, "with_payload", true);
    if (min_score > 0.0f) {
        csilk_json_add_number(root, "score_threshold", (double)min_score);
    }

    csilk_json_t* filter = csilk_json_object();
    csilk_json_t* must = csilk_json_array();
    csilk_json_t* must_not = csilk_json_array();

    /* 强租户隔离与仅检索 active 条目，排除情景摘要点 */
    qdrant_append_match_int(must, "user_id", user_id);
    qdrant_append_match_str(must, "status", "active");
    qdrant_append_match_str(must_not, "doc_type", "session_summary");

    if (ledger_id > 0) {
        csilk_json_t* c_lid = csilk_json_object();
        csilk_json_t* m_lid = csilk_json_object();
        csilk_json_t* any_arr = csilk_json_array();
        csilk_json_array_append(any_arr, csilk_json_int(0));
        csilk_json_array_append(any_arr, csilk_json_int(ledger_id));
        csilk_json_add_array(m_lid, "any", any_arr);
        csilk_json_add_string(c_lid, "key", "ledger_id");
        csilk_json_add_object(c_lid, "match", m_lid);
        csilk_json_array_append(must, c_lid);
    }

    /* 过滤已过期记忆（兼容无 expires_ts 字段的旧点、0 表示永不过期、以及 >= 当前时间） */
    {
        csilk_json_t* c_exp = csilk_json_object();
        csilk_json_t* exp_should = csilk_json_array();

        csilk_json_t* s1 = csilk_json_object();
        csilk_json_t* ie1 = csilk_json_object();
        csilk_json_add_string(ie1, "key", "expires_ts");
        csilk_json_add_object(s1, "is_empty", ie1);
        csilk_json_array_append(exp_should, s1);

        qdrant_append_match_int(exp_should, "expires_ts", 0);

        csilk_json_t* s3 = csilk_json_object();
        csilk_json_t* r3 = csilk_json_object();
        csilk_json_add_int(r3, "gte", (int64_t)time(NULL));
        csilk_json_add_string(s3, "key", "expires_ts");
        csilk_json_add_object(s3, "range", r3);
        csilk_json_array_append(exp_should, s3);

        csilk_json_add_array(c_exp, "should", exp_should);
        csilk_json_array_append(must, c_exp);
    }

    csilk_json_add_array(filter, "must", must);
    csilk_json_add_array(filter, "must_not", must_not);
    csilk_json_add_object(root, "filter", filter);
    return qdrant_execute_search_query(cfg, root, out_hits, max_hits, out_count, err_buf, err_sz);
}

int
qdrant_search_sessions(const ai_vector_config_t* cfg,
                       const float*              vec,
                       size_t                    dim,
                       int64_t                   user_id,
                       int64_t                   exclude_session_id,
                       int                       limit,
                       float                     min_score,
                       mf_vector_hit_t*          out_hits,
                       size_t                    max_hits,
                       size_t*                   out_count,
                       char*                     err_buf,
                       size_t                    err_sz)
{
    if (out_count) {
        *out_count = 0;
    }
    if (!cfg || !vec || dim == 0 || user_id <= 0 || !out_hits || max_hits == 0 || !out_count) {
        qdrant_set_err(err_buf, err_sz, "invalid session search arguments");
        return -1;
    }
    if (limit <= 0 || (size_t)limit > max_hits) {
        limit = (int)max_hits;
    }

    csilk_json_t* root = csilk_json_object();
    csilk_json_add_array(root, "vector", qdrant_float_vec_to_json(vec, dim));
    csilk_json_add_int(root, "limit", limit);
    csilk_json_add_bool(root, "with_payload", true);
    if (min_score > 0.0f) {
        csilk_json_add_number(root, "score_threshold", (double)min_score);
    }

    csilk_json_t* filter = csilk_json_object();
    csilk_json_t* must = csilk_json_array();
    qdrant_append_match_int(must, "user_id", user_id);
    qdrant_append_match_str(must, "doc_type", "session_summary");
    csilk_json_add_array(filter, "must", must);
    if (exclude_session_id > 0) {
        csilk_json_t* must_not = csilk_json_array();
        qdrant_append_match_int(must_not, "session_id", exclude_session_id);
        csilk_json_add_array(filter, "must_not", must_not);
    }
    csilk_json_add_object(root, "filter", filter);
    return qdrant_execute_search_query(cfg, root, out_hits, max_hits, out_count, err_buf, err_sz);
}

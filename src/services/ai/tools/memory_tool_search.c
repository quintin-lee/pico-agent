#include "services/ai/tools/memory_tool_priv.h"
#include "application/ai/config_provider.h"
#include "common/ai_config.h"
#include "common/db.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "services/ai/memory/embedding_client.h"
#include "services/ai/memory/memory_ranker.h"
#include "services/ai/memory/vector_store.h"
#include "services/ai/tools/tool_helpers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    size_t idx;
    int    lex_score;
    bool   lex_hit;
    int    lex_rank;
    int    vec_rank;
    double final_score;
    char   match_mode[16];
} sess_rank_t;

static int
cmp_sess_lex_desc(const void* a, const void* b)
{
    const sess_rank_t* ra = (const sess_rank_t*)a;
    const sess_rank_t* rb = (const sess_rank_t*)b;
    if (rb->lex_score != ra->lex_score) {
        return rb->lex_score - ra->lex_score;
    }
    return (ra->idx > rb->idx) - (ra->idx < rb->idx);
}

static int
cmp_sess_rank_desc(const void* a, const void* b)
{
    const sess_rank_t* ra = (const sess_rank_t*)a;
    const sess_rank_t* rb = (const sess_rank_t*)b;
    if (rb->final_score > ra->final_score + 1e-9) {
        return 1;
    }
    if (ra->final_score > rb->final_score + 1e-9) {
        return -1;
    }
    return (ra->idx > rb->idx) - (ra->idx < rb->idx);
}

char*
memory_tool_priv_exec_search_past_sessions(const ai_tool_t*         tool,
                                           const ai_tool_context_t* ctx,
                                           const csilk_json_t*      args)
{
    (void)tool;
    if (!ai_tool_ctx_valid(ctx)) {
        return ai_tool_json_error("invalid context", 0);
    }
    const char* query = args ? csilk_json_get_string(args, "query") : NULL;
    int64_t     lim_i = args ? db_get_int(args, "limit") : 0;
    size_t      limit = (lim_i > 0 && lim_i <= 15) ? (size_t)lim_i : 5;

    csilk_json_t* rows = mf_ai_summary_list_recent(
        (csilk_db_pool_t*)ctx->pool, ctx->user_id, ctx->session_id, 60);
    if (!rows || !csilk_json_is_array(rows) || csilk_json_array_size(rows) == 0) {
        if (rows) {
            csilk_json_free(rows);
        }
        csilk_json_t* empty = csilk_json_object();
        csilk_json_add_number(empty, "total", 0);
        csilk_json_add_array(empty, "sessions", csilk_json_array());
        return ai_tool_json_serialize_free(empty);
    }

    mem_query_token_t qtoks[MEM_MAX_QUERY_TOKENS];
    double            qidf[MEM_MAX_QUERY_TOKENS];
    size_t            qtok_cnt = 0;
    bool              has_q = (query && query[0] != '\0');
    if (has_q) {
        ai_memory_tokenize(query, qtoks, &qtok_cnt);
        ai_memory_append_domain_tokens(query, NULL, qtoks, &qtok_cnt);
        ai_memory_compute_idf(rows, qtoks, qtok_cnt, qidf);
    }

    size_t       n = csilk_json_array_size(rows);
    sess_rank_t* ranks = (sess_rank_t*)calloc(n, sizeof(sess_rank_t));
    if (!ranks) {
        csilk_json_free(rows);
        return ai_tool_json_error("out of memory", 0);
    }

    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* r = csilk_json_array_get(rows, i);
        const char*         t = r ? csilk_json_get_string(r, "title") : "";
        const char*         s = r ? csilk_json_get_string(r, "summary_text") : "";
        ranks[i].idx = i;
        ranks[i].lex_rank = -1;
        ranks[i].vec_rank = -1;
        if (!has_q || qtok_cnt == 0) {
            ranks[i].lex_score = (int)(n - i);
            ranks[i].lex_hit = true;
            ranks[i].final_score = (double)(n - i);
            snprintf(ranks[i].match_mode, sizeof(ranks[i].match_mode), "recent");
        } else {
            bool hit = false;
            int  sc = ai_memory_score_lexical(t ? t : "", "", s ? s : "", qtoks, qidf, qtok_cnt, &hit);
            ranks[i].lex_score = sc;
            ranks[i].lex_hit = hit;
            ranks[i].final_score = (double)sc;
            snprintf(ranks[i].match_mode, sizeof(ranks[i].match_mode), "%s", hit ? "lexical" : "");
        }
    }

    ai_privacy_mode_t mode = ai_tool_effective_privacy_mode(ctx);
    mf_vector_hit_t   vhits[10];
    size_t            vhcnt = 0;
    if (has_q) {
        ai_config_t*            cfg = ai_config_acquire();
        ai_vector_config_t      vcfg;
        ai_embedding_endpoint_t ep;
        ai_vector_config_resolve_effective(cfg ? &cfg->vector : NULL, &vcfg);
        ai_embedding_resolve_endpoint(cfg, &vcfg, &ep);
        if (cfg) {
            ai_config_release(cfg);
        }
        if (mf_vector_store_is_enabled(&vcfg) && ai_embedding_allowed_for_privacy(mode, &ep)) {
            float* qvec = NULL;
            size_t qdim = 0;
            char   err[128] = {0};
            if (ai_embedding_generate_ex(
                    &ep, query, "query", ep.is_local ? 2000 : 4000, &qvec, &qdim, err, sizeof(err)) ==
                    0 &&
                qvec && qdim > 0) {
                (void)mf_vector_store_search_sessions(&vcfg,
                                                      qvec,
                                                      qdim,
                                                      ctx->user_id,
                                                      ctx->session_id,
                                                      10,
                                                      0.30f,
                                                      vhits,
                                                      10,
                                                      &vhcnt,
                                                      err,
                                                      sizeof(err));
            }
            free(qvec);
        }
        explicit_bzero(&vcfg, sizeof(vcfg));
        ai_embedding_endpoint_clear(&ep);
    }

    if (has_q && vhcnt > 0) {
        qsort(ranks, n, sizeof(sess_rank_t), cmp_sess_lex_desc);
        int next_lex = 0;
        for (size_t i = 0; i < n; i++) {
            if (ranks[i].lex_hit) {
                ranks[i].lex_rank = next_lex++;
            }
            const csilk_json_t* r = csilk_json_array_get(rows, ranks[i].idx);
            int64_t             sid = r ? db_get_int(r, "session_id") : 0;
            int                 vrank = -1;
            float               vscore = 0.0f;
            for (size_t k = 0; k < vhcnt; k++) {
                if (vhits[k].session_id == sid || vhits[k].id == (1000000000000LL + sid)) {
                    vrank = (int)k;
                    vscore = vhits[k].score;
                    break;
                }
            }
            ranks[i].vec_rank = vrank;
            double lex_rrf =
                (ranks[i].lex_rank >= 0) ? (1.0 / (20.0 + (double)ranks[i].lex_rank)) : 0.0;
            double vec_rrf = (vrank >= 0) ? (1.3 / (20.0 + (double)vrank)) : 0.0;
            double vec_bonus = (vrank >= 0) ? ((double)vscore * 120.0) : 0.0;
            ranks[i].final_score =
                (double)ranks[i].lex_score + (lex_rrf + vec_rrf) * 2000.0 + vec_bonus;
            if (vrank >= 0) {
                snprintf(ranks[i].match_mode,
                         sizeof(ranks[i].match_mode),
                         "%s",
                         ranks[i].lex_hit ? "hybrid" : "vector");
            }
        }
    }

    if (n > 1) {
        qsort(ranks, n, sizeof(sess_rank_t), cmp_sess_rank_desc);
    }

    csilk_json_t* out_arr = csilk_json_array();
    for (size_t i = 0; i < n && csilk_json_array_size(out_arr) < limit; i++) {
        if (has_q && qtok_cnt > 0 && !ranks[i].lex_hit && ranks[i].vec_rank < 0) {
            continue;
        }
        const csilk_json_t* r = csilk_json_array_get(rows, ranks[i].idx);
        csilk_json_t*       item = csilk_json_object();
        csilk_json_add_int(item, "session_id", db_get_int(r, "session_id"));
        csilk_json_add_string(item, "title", csilk_json_get_string(r, "title"));
        csilk_json_add_string(item, "summary", csilk_json_get_string(r, "summary_text"));
        csilk_json_add_string(item, "updated_at", csilk_json_get_string(r, "updated_at"));
        csilk_json_add_string(item, "match_mode", ranks[i].match_mode);
        csilk_json_add_number(item, "score", ranks[i].final_score);
        csilk_json_array_append(out_arr, item);
    }
    free(ranks);
    csilk_json_free(rows);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_number(res, "total", (double)csilk_json_array_size(out_arr));
    csilk_json_add_array(res, "sessions", out_arr);
    return memory_tool_priv_serialize_with_privacy(res, mode);
}

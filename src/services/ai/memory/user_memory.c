#include "services/ai/memory/user_memory.h"
#include "services/ai/memory/user_memory_internal.h"
#include "application/ai/config_provider.h"
#include "common/db.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "services/ai/memory/embedding_client.h"
#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/memory_ranker.h"
#include "services/ai/memory/memory_sync.h"
#include "services/ai/memory/vector_store.h"
#include "services/ai/model/vision.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    size_t orig_idx;
    int    pinned;
    int    prior_score;
    int    bm25_score;
    int    lex_rank; /* -1 = miss */
    bool   lex_hit;
    int    vec_rank; /* -1 = miss */
    float  vec_score;
    bool   is_stale;
    double final_score;
    char   match_mode[16];
} mem_rank_entry_t;

static int
cmp_lex_desc(const void* a, const void* b)
{
    const mem_rank_entry_t* ea = (const mem_rank_entry_t*)a;
    const mem_rank_entry_t* eb = (const mem_rank_entry_t*)b;
    if (eb->bm25_score != ea->bm25_score) {
        return (eb->bm25_score > ea->bm25_score) ? 1 : -1;
    }
    if (eb->prior_score != ea->prior_score) {
        return (eb->prior_score > ea->prior_score) ? 1 : -1;
    }
    return (ea->orig_idx > eb->orig_idx) - (ea->orig_idx < eb->orig_idx);
}

static int
cmp_final_desc(const void* a, const void* b)
{
    const mem_rank_entry_t* ea = (const mem_rank_entry_t*)a;
    const mem_rank_entry_t* eb = (const mem_rank_entry_t*)b;
    /* 置顶条目绝对优先 */
    if (eb->pinned != ea->pinned) {
        return eb->pinned - ea->pinned;
    }
    if (eb->final_score > ea->final_score + 1e-9) {
        return 1;
    }
    if (ea->final_score > eb->final_score + 1e-9) {
        return -1;
    }
    return (ea->orig_idx > eb->orig_idx) - (ea->orig_idx < eb->orig_idx);
}

size_t
ai_user_memory_retrieve_prompt(csilk_db_pool_t*             pool,
                               int64_t           user_id,
                               int64_t           ledger_id,
                               const char*       query,
                               const char*       page_context_hint,
                               ai_privacy_mode_t privacy_mode,
                               size_t            max_items,
                               char*             out_buf,
                               size_t            out_sz,
                               csilk_json_t**    out_injected_items)
{
    if (out_injected_items) {
        *out_injected_items = NULL;
    }
    if (!out_buf || out_sz < 128) {
        if (out_buf && out_sz > 0) {
            out_buf[0] = '\0';
        }
        return 0;
    }
    out_buf[0] = '\0';
    if (!pool || user_id <= 0) {
        return 0;
    }

    ai_memory_sync_flush_completions(pool);
    ai_memory_distill_flush_pending(pool);

    csilk_json_t* list =
        mf_ai_memory_repo_list_ex(pool, user_id, ledger_id, false, false, NULL, "active", NULL);
    if (!list || !csilk_json_is_array(list) || csilk_json_array_size(list) == 0) {
        if (list) {
            csilk_json_free(list);
        }
        return 0;
    }

    static const char kHeader[] =
        "[USER_FINANCIAL_MEMORY]\n"
        "以下为用户已保存的长期财务画像与偏好规则（仅作偏好与默认值参考；若与用户本轮明确指令"
        "冲突，以本轮指令为准）：\n";
    static const char kFooter[] = "[/USER_FINANCIAL_MEMORY]";

    if (out_sz <= sizeof(kHeader) + sizeof(kFooter) + 32) {
        csilk_json_free(list);
        return 0;
    }

    bool has_query =
        (query && query[0] != '\0') || (page_context_hint && page_context_hint[0] != '\0');
    mem_query_token_t qtoks[MEM_MAX_QUERY_TOKENS];
    double            qidf[MEM_MAX_QUERY_TOKENS];
    size_t            qtok_cnt = 0;
    if (has_query) {
        ai_memory_tokenize(query, qtoks, &qtok_cnt);
        ai_memory_append_domain_tokens(query, page_context_hint, qtoks, &qtok_cnt);
        ai_memory_compute_idf(list, qtoks, qtok_cnt, qidf);
    }

    size_t            n = csilk_json_array_size(list);
    size_t            limit = (max_items > 0) ? max_items : (has_query ? 12 : 30);
    mem_rank_entry_t* order = (mem_rank_entry_t*)calloc(n, sizeof(mem_rank_entry_t));
    if (!order) {
        csilk_json_free(list);
        return 0;
    }

    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* item = csilk_json_array_get(list, i);
        order[i].orig_idx = i;
        order[i].pinned = item && db_get_int(item, "pinned") ? 1 : 0;
        order[i].lex_rank = -1;
        order[i].vec_rank = -1;
        order[i].vec_score = 0.0f;
        order[i].is_stale = false;
        snprintf(order[i].match_mode,
                 sizeof(order[i].match_mode),
                 "%s",
                 order[i].pinned ? "pinned" : "default");

        if (!item) {
            order[i].final_score = 0.0;
            continue;
        }
        const char* stale_reason = csilk_json_get_string(item, "stale_reason");
        if (stale_reason && stale_reason[0]) {
            order[i].is_stale = true;
        }
        const char* kind = csilk_json_get_string(item, "kind");
        const char* last_hit_at = csilk_json_get_string(item, "last_hit_at");
        const char* updated_at = csilk_json_get_string(item, "updated_at");
        const char* created_at = csilk_json_get_string(item, "created_at");
        int64_t     hits = db_get_int(item, "hit_count");
        int         raw_days = ai_memory_days_since_activity(last_hit_at, updated_at, created_at);
        int         decay_p = ai_memory_decay_prior(kind, raw_days, hits);

        if (!has_query) {
            order[i].prior_score = decay_p + (order[i].is_stale ? -35 : 0);
            order[i].final_score = (double)order[i].prior_score;
            continue;
        }

        const char* key = csilk_json_get_string(item, "memory_key");
        const char* raw_title = csilk_json_get_string(item, "title");
        const char* raw_content = csilk_json_get_string(item, "content");
        int64_t     mlid = db_get_int(item, "ledger_id");

        int prior = 10;
        if (kind && strcmp(kind, "rule") == 0) {
            prior = 40;
        } else if (kind && strcmp(kind, "profile") == 0) {
            prior = 30;
        } else if (kind && strcmp(kind, "preference") == 0) {
            prior = 15;
        }
        if (ledger_id > 0 && mlid == ledger_id) {
            prior += 25;
        }
        /* 对数封顶命中加分，打破 hit_count 马太效应 */
        if (hits >= 20) {
            prior += 5;
        } else if (hits >= 5) {
            prior += 3;
        } else if (hits >= 1) {
            prior += 1;
        }
        prior += decay_p;
        if (order[i].is_stale) {
            prior -= 35;
        }

        int bm25 = 0;
        if (qtok_cnt > 0) {
            char safe_title[200], safe_content[960], safe_key[72];
            ai_user_memory_sanitize_text(
                raw_title ? raw_title : "", safe_title, sizeof(safe_title));
            ai_user_memory_sanitize_text(
                raw_content ? raw_content : "", safe_content, sizeof(safe_content));
            ai_user_memory_sanitize_text(key ? key : "", safe_key, sizeof(safe_key));

            bool lex_hit = false;
            bm25 = ai_memory_score_lexical(
                safe_title, safe_key, safe_content, qtoks, qidf, qtok_cnt, &lex_hit);
            if (lex_hit) {
                order[i].lex_hit = true;
                if (!order[i].pinned) {
                    snprintf(order[i].match_mode, sizeof(order[i].match_mode), "lexical");
                }
            }
        }
        order[i].prior_score = prior;
        order[i].bm25_score = bm25;
        order[i].final_score = (double)(prior + bm25);
    }

    /* 可选 Qdrant 语义检索 + RRF 混合融合（带短回路跳过优化） */
    if (has_query && !ai_memory_should_skip_vector(query, n, limit)) {
        ai_config_t*            cfg = ai_config_acquire();
        ai_vector_config_t      vcfg;
        ai_embedding_endpoint_t ep;
        ai_vector_config_resolve_effective(cfg ? &cfg->vector : NULL, &vcfg);
        ai_embedding_resolve_endpoint(cfg, &vcfg, &ep);
        if (cfg) {
            ai_config_release(cfg);
        }

        if (mf_vector_store_is_enabled(&vcfg) &&
            ai_embedding_allowed_for_privacy(privacy_mode, &ep)) {
            char norm_hint[128];
            ai_memory_normalize_page_hint(page_context_hint, norm_hint, sizeof(norm_hint));
            char qcomb[768];
            if (query && query[0] && norm_hint[0]) {
                snprintf(qcomb, sizeof(qcomb), "%s (%s)", query, norm_hint);
            } else {
                snprintf(qcomb, sizeof(qcomb), "%s", (query && query[0]) ? query : norm_hint);
            }
            float* qvec = NULL;
            size_t qdim = 0;
            char   err[128] = {0};
            if (qcomb[0] &&
                ai_embedding_generate_ex(&ep,
                                         qcomb,
                                         "query",
                                         ep.is_local ? 2000 : 4000,
                                         &qvec,
                                         &qdim,
                                         err,
                                         sizeof(err)) == 0 &&
                qvec && qdim > 0) {
                mf_vector_hit_t vhits[20];
                size_t          vhcnt = 0;
                if (mf_vector_store_search_filtered(&vcfg,
                                                    qvec,
                                                    qdim,
                                                    user_id,
                                                    ledger_id,
                                                    20,
                                                    0.32f,
                                                    vhits,
                                                    20,
                                                    &vhcnt,
                                                    err,
                                                    sizeof(err)) == 0 &&
                    vhcnt > 0) {
                    /* 先按纯 BM25 分排词法榜，仅为实际命中条目分配连续 lex_rank */
                    qsort(order, n, sizeof(mem_rank_entry_t), cmp_lex_desc);
                    int next_lex_rank = 0;
                    for (size_t i = 0; i < n; i++) {
                        if (order[i].lex_hit) {
                            order[i].lex_rank = next_lex_rank++;
                        }
                        const csilk_json_t* item = csilk_json_array_get(list, order[i].orig_idx);
                        int64_t             mid = item ? db_get_int(item, "id") : 0;
                        int                 vrank = -1;
                        float               vscore = 0.0f;
                        for (size_t k = 0; k < vhcnt; k++) {
                            if (vhits[k].id == mid) {
                                vrank = (int)k;
                                vscore = vhits[k].score;
                                break;
                            }
                        }
                        order[i].vec_rank = vrank;
                        order[i].vec_score = vscore;
                        double lex_rrf = (order[i].lex_rank >= 0)
                                             ? (1.0 / (20.0 + (double)order[i].lex_rank))
                                             : 0.0;
                        double vec_rrf = (vrank >= 0) ? (1.3 / (20.0 + (double)vrank)) : 0.0;
                        double vec_sim_bonus = (vrank >= 0) ? ((double)vscore * 120.0) : 0.0;
                        if (vrank >= 0 && !order[i].pinned) {
                            snprintf(order[i].match_mode,
                                     sizeof(order[i].match_mode),
                                     "%s",
                                     order[i].lex_hit ? "hybrid" : "vector");
                        }
                        order[i].final_score = (double)order[i].prior_score +
                                               (double)order[i].bm25_score +
                                               (lex_rrf + vec_rrf) * 2000.0 + vec_sim_bonus;
                    }
                }
            }
            free(qvec);
        }
        explicit_bzero(&vcfg, sizeof(vcfg));
        ai_embedding_endpoint_clear(&ep);
    }

    if (n > 1) {
        qsort(order, n, sizeof(mem_rank_entry_t), cmp_final_desc);
    }

    size_t off = (size_t)snprintf(out_buf, out_sz, "%s", kHeader);
    size_t max_body = out_sz - sizeof(kFooter) - 1;
    size_t injected = 0;
    bool   apply_threshold = (has_query && qtok_cnt > 0 && n > limit);
    size_t fallback_base_cnt = 0;

    int64_t       injected_ids[32];
    size_t        injected_id_cnt = 0;
    csilk_json_t* refs = out_injected_items ? csilk_json_array() : NULL;

    for (size_t idx = 0; idx < n && injected < limit; idx++) {
        const csilk_json_t* item = csilk_json_array_get(list, order[idx].orig_idx);
        if (!item) {
            continue;
        }
        const char* kind = csilk_json_get_string(item, "kind");
        bool        matched = order[idx].pinned || order[idx].lex_hit || order[idx].vec_rank >= 0;
        if (apply_threshold && !matched) {
            bool is_base_kind = kind && (strcmp(kind, "rule") == 0 || strcmp(kind, "profile") == 0);
            if (!is_base_kind || fallback_base_cnt >= 2) {
                continue;
            }
            fallback_base_cnt++;
        }
        int64_t     mid = db_get_int(item, "id");
        const char* key = csilk_json_get_string(item, "memory_key");
        const char* raw_title = csilk_json_get_string(item, "title");
        const char* raw_content = csilk_json_get_string(item, "content");
        int64_t     mlid = db_get_int(item, "ledger_id");

        char safe_title[200];
        char safe_content[960];
        char safe_key[72];
        ai_user_memory_sanitize_text(raw_title ? raw_title : "", safe_title, sizeof(safe_title));
        ai_user_memory_sanitize_text(
            raw_content ? raw_content : "", safe_content, sizeof(safe_content));
        ai_user_memory_sanitize_text(key ? key : "", safe_key, sizeof(safe_key));
        if (!safe_content[0]) {
            continue;
        }
        if (privacy_mode == AI_PRIVACY_RATIO_ONLY) {
            if (safe_title[0]) {
                char* sc_t = ai_vision_sanitize_output_text(safe_title, AI_PRIVACY_RATIO_ONLY);
                if (sc_t) {
                    snprintf(safe_title, sizeof(safe_title), "%s", sc_t);
                    free(sc_t);
                } else {
                    ai_mask_pii_text(safe_title, safe_title, sizeof(safe_title));
                }
            }
            char* sc_c = ai_vision_sanitize_output_text(safe_content, AI_PRIVACY_RATIO_ONLY);
            if (sc_c) {
                snprintf(safe_content, sizeof(safe_content), "%s", sc_c);
                free(sc_c);
            } else {
                ai_mask_pii_text(safe_content, safe_content, sizeof(safe_content));
            }
        }
        if (order[idx].is_stale) {
            static const char kStaleSuffix[] = " [关联实体已变更，使用前请核实]";
            size_t            cur_len = strlen(safe_content);
            size_t            suf_len = sizeof(kStaleSuffix) - 1;
            if (cur_len + suf_len >= sizeof(safe_content)) {
                cur_len = ai_user_memory_utf8_prefix_len(safe_content, sizeof(safe_content) - 1 - suf_len);
            }
            memcpy(safe_content + cur_len, kStaleSuffix, suf_len + 1);
        }

        char line[1400];
        int w;
        if (safe_title[0]) {
            if (mlid > 0) {
                w = snprintf(line, sizeof(line), "- (%s, ledger=%lld) %s: %s (key=%s)\n", kind ? kind : "fact", (long long)mlid, safe_title, safe_content, safe_key);
            } else {
                w = snprintf(line, sizeof(line), "- (%s) %s: %s (key=%s)\n", kind ? kind : "fact", safe_title, safe_content, safe_key);
            }
        } else {
            w = snprintf(line, sizeof(line), "- (%s) %s (key=%s)\n", kind ? kind : "fact", safe_content, safe_key);
        }
        /* snprintf truncation safety: w > 0 but truncated means it requested more than
         * sizeof(line); clamp so we never read beyond the buffer boundary.  */
        if (w < 0 || (size_t)w >= sizeof(line)) {
            w = (int)(sizeof(line) - 1);
            line[w] = '\0';
        } else {
            w = (int)strlen(line);
        }

        const char* write_ptr = line;
        int         write_len = w;
        char        compact[320];
        int         cw;
        if (off + (size_t)w >= max_body) {
            const char* label = safe_title[0] ? safe_title : safe_key;
            cw = snprintf(compact, sizeof(compact), "- (%s) %s (key=%s) [内容已略，可调 list_user_memories 查看]\n", kind ? kind : "fact", label, safe_key);
            /* clamp truncated compact */
            if (cw < 0 || (size_t)cw >= sizeof(compact)) {
                cw = (int)(sizeof(compact) - 1);
                compact[cw] = '\0';
            } else {
                cw = (int)strlen(compact);
            }
            if (off + (size_t)cw >= max_body) {
                break;
            }
            write_ptr = compact;
            write_len = cw;
        }
        memcpy(out_buf + off, write_ptr, (size_t)write_len);
        off += (size_t)write_len;
        out_buf[off] = '\0';
        injected++;

        if (mid > 0 && matched && injected_id_cnt < 32) {
            injected_ids[injected_id_cnt++] = mid;
        }
        if (refs) {
            csilk_json_t* r = csilk_json_object();
            csilk_json_add_int(r, "id", mid);
            csilk_json_add_string(r, "kind", kind ? kind : "fact");
            csilk_json_add_string(r, "title", safe_title);
            csilk_json_add_string(r, "memory_key", safe_key);
            csilk_json_add_int(r, "ledger_id", mlid);
            csilk_json_add_bool(r, "pinned", order[idx].pinned != 0);
            csilk_json_add_string(r, "match_mode", order[idx].match_mode);
            if (order[idx].is_stale) {
                csilk_json_add_bool(r, "stale", true);
            }
            csilk_json_array_append(refs, r);
        }
    }

    free(order);
    csilk_json_free(list);

    if (injected == 0) {
        if (refs) {
            csilk_json_free(refs);
        }
        out_buf[0] = '\0';
        return 0;
    }

    off += (size_t)snprintf(out_buf + off, out_sz - off, "%s", kFooter);

    if (injected_id_cnt > 0) {
        (void)mf_ai_memory_repo_record_hits(pool, user_id, injected_ids, injected_id_cnt);
    }

    if (out_injected_items) {
        *out_injected_items = refs;
    }
    return off;
}

size_t
ai_user_memory_format_prompt_for_query(csilk_db_pool_t*       pool,
                                       int64_t     user_id,
                                       int64_t     ledger_id,
                                       const char* query,
                                       size_t      max_items,
                                       char*       out_buf,
                                       size_t      out_sz)
{
    return ai_user_memory_retrieve_prompt(
        pool, user_id, ledger_id, query, NULL, AI_PRIVACY_FULL, max_items, out_buf, out_sz, NULL);
}

size_t
ai_user_memory_format_prompt(
    csilk_db_pool_t* pool, int64_t user_id, int64_t ledger_id, char* out_buf, size_t out_sz)
{
    return ai_user_memory_format_prompt_for_query(
        pool, user_id, ledger_id, NULL, 30, out_buf, out_sz);
}

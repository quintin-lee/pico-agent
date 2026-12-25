#include "application/ai/memory_usecases.h"
#include "application/ai/config_provider.h"
#include "common/db.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "services/ai/memory/embedding_client.h"
#include "services/ai/memory/memory_ranker.h"
#include "services/ai/memory/vector_store.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static bool
vec_is_expired_date(const char* expires_at)
{
    if (!expires_at || !expires_at[0]) {
        return false;
    }
    time_t    now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char today[16];
    strftime(today, sizeof(today), "%Y-%m-%d", &tm_now);
    return strncmp(expires_at, today, 10) < 0;
}

void
mf_memory_vector_try_dedup(csilk_db_pool_t*            pool,
                           const mf_memory_save_cmd_t* cmd,
                           const char*                 clean_title,
                           const char*                 clean_content,
                           char*                       norm_key,
                           size_t                      norm_key_sz,
                           csilk_json_t**              io_existing,
                           bool*                       out_dedup_merged,
                           csilk_json_t**              out_similar_arr)
{
    *out_dedup_merged = false;
    *out_similar_arr = NULL;
    if (*io_existing) {
        return;
    }

    ai_config_t*            cfg = ai_config_acquire();
    ai_vector_config_t      vcfg;
    ai_embedding_endpoint_t ep;
    ai_vector_config_resolve_effective(cfg ? &cfg->vector : NULL, &vcfg);
    ai_embedding_resolve_endpoint(cfg, &vcfg, &ep);
    if (cfg) {
        ai_config_release(cfg);
    }

    if (!mf_vector_store_is_enabled(&vcfg) ||
        !ai_embedding_allowed_for_privacy((ai_privacy_mode_t)cmd->privacy_mode, &ep)) {
        explicit_bzero(&vcfg, sizeof(vcfg));
        ai_embedding_endpoint_clear(&ep);
        return;
    }

    char qtext[1200];
    if (clean_title[0]) {
        snprintf(qtext, sizeof(qtext), "[%s] %s: %s", cmd->kind, clean_title, clean_content);
    } else {
        snprintf(qtext, sizeof(qtext), "[%s] %s", cmd->kind, clean_content);
    }

    float* vec = NULL;
    size_t dim = 0;
    char   err[128] = {0};
    if (ai_embedding_generate_ex(
            &ep, qtext, "query", ep.is_local ? 2000 : 5000, &vec, &dim, err, sizeof(err)) == 0 &&
        vec && dim > 0) {
        mf_vector_hit_t hits[5];
        size_t          hcnt = 0;
        if (mf_vector_store_search_filtered(&vcfg,
                                            vec,
                                            dim,
                                            cmd->user_id,
                                            3,
                                            0.85f,
                                            hits,
                                            5,
                                            &hcnt,
                                            err,
                                            sizeof(err)) == 0 &&
            hcnt > 0) {
            for (size_t i = 0; i < hcnt; i++) {
                if (hits[i].id <= 0) {
                    continue;
                }
                csilk_json_t* cand = mf_ai_memory_repo_get(pool, cmd->user_id, hits[i].id);
                if (!cand) {
                    continue;
                }
                const char* cst = csilk_json_get_string(cand, "status");
                const char* cexp = csilk_json_get_string(cand, "expires_at");
                if ((cst && cst[0] && strcmp(cst, "active") != 0) || vec_is_expired_date(cexp)) {
                    csilk_json_free(cand);
                    continue;
                }
                if (hits[i].score >= 0.92f && !*io_existing &&
                    db_get_int(cand, "locked") == 0 && db_get_int(cand, "enabled") == 1 &&
                    strcmp(csilk_json_get_string(cand, "kind") ? csilk_json_get_string(cand, "kind")
                                                               : "",
                           cmd->kind) == 0) {
                    const char* ck = csilk_json_get_string(cand, "memory_key");
                    if (ck && ck[0]) {
                        snprintf(norm_key, norm_key_sz, "%s", ck);
                        *io_existing = cand;
                        *out_dedup_merged = true;
                        break;
                    }
                }
                if (!*out_similar_arr) {
                    *out_similar_arr = csilk_json_array();
                }
                csilk_json_t* sim = csilk_json_object();
                csilk_json_add_int(sim, "id", hits[i].id);
                csilk_json_add_string(
                    sim, "memory_key", csilk_json_get_string(cand, "memory_key"));
                csilk_json_add_string(sim, "title", csilk_json_get_string(cand, "title"));
                csilk_json_add_number(sim, "score", (double)hits[i].score);
                csilk_json_array_append(*out_similar_arr, sim);
                csilk_json_free(cand);
            }
        }
    }
    free(vec);
    explicit_bzero(&vcfg, sizeof(vcfg));
    ai_embedding_endpoint_clear(&ep);
}

void
mf_memory_lexical_try_dedup(csilk_db_pool_t*            pool,
                            const mf_memory_save_cmd_t* cmd,
                            const char*                 clean_title,
                            const char*                 clean_content,
                            char*                       norm_key,
                            size_t                      norm_key_sz,
                            csilk_json_t**              io_existing,
                            bool*                       out_dedup_merged,
                            csilk_json_t**              out_similar_arr)
{
    if (!pool || !cmd || !io_existing || *io_existing || !clean_content || !clean_content[0]) {
        return;
    }
    csilk_json_t* list = mf_ai_memory_repo_list_ex(
        pool, cmd->user_id, false, false, cmd->kind, "active", NULL);
    if (!list || !csilk_json_is_array(list)) {
        if (list) {
            csilk_json_free(list);
        }
        return;
    }

    char cand_text[1200];
    snprintf(cand_text, sizeof(cand_text), "%s %s", clean_title ? clean_title : "", clean_content);

    size_t n = csilk_json_array_size(list);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* cand = csilk_json_array_get(list, i);
        if (!cand) {
            continue;
        }
        const char* ct = csilk_json_get_string(cand, "title");
        const char* cc = csilk_json_get_string(cand, "content");
        const char* ck = csilk_json_get_string(cand, "memory_key");
        if (!ck || !ck[0] || !cc || !cc[0]) {
            continue;
        }
        char row_text[1200];
        snprintf(row_text, sizeof(row_text), "%s %s", ct ? ct : "", cc);
        double sim = ai_memory_lexical_overlap(cand_text, row_text);
        if (sim >= 0.85 && db_get_int(cand, "locked") == 0 && db_get_int(cand, "enabled") == 1 &&
            !*io_existing) {
            snprintf(norm_key, norm_key_sz, "%s", ck);
            *io_existing = csilk_json_copy(cand);
            if (out_dedup_merged) {
                *out_dedup_merged = true;
            }
            break;
        }
        if (sim >= 0.60 && out_similar_arr) {
            if (!*out_similar_arr) {
                *out_similar_arr = csilk_json_array();
            }
            if (csilk_json_array_size(*out_similar_arr) < 3) {
                csilk_json_t* s = csilk_json_object();
                csilk_json_add_int(s, "id", db_get_int(cand, "id"));
                csilk_json_add_string(s, "memory_key", ck);
                csilk_json_add_string(s, "title", ct ? ct : "");
                csilk_json_add_number(s, "score", sim);
                csilk_json_array_append(*out_similar_arr, s);
            }
        }
    }
    csilk_json_free(list);
}

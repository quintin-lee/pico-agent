/**
 * @file memory_ranker.h
 * @brief Long-term memory lexical tokenization, BM25/IDF scoring and retrieval short-circuit decisions
 */
#pragma once

#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MEM_MAX_QUERY_TOKENS 64

typedef struct {
    char tok[24];
} mem_query_token_t;

void    ai_memory_tokenize(const char* text, mem_query_token_t* out, size_t* count);
void    ai_memory_append_domain_tokens(const char*        query,
                                       const char*        page_hint,
                                       mem_query_token_t* out,
                                       size_t*            cnt);
void    ai_memory_normalize_page_hint(const char* page_hint, char* out, size_t out_sz);
bool    ai_memory_should_skip_vector(const char* query, size_t active_count, size_t limit);
double  ai_memory_lexical_overlap(const char* text_a, const char* text_b);
int     ai_memory_days_since(const char* ts);
int     ai_memory_days_since_activity(const char* last_hit_at,
                                      const char* updated_at,
                                      const char* created_at);
double  ai_memory_effective_age_days(int raw_days, int64_t hit_count);
int     ai_memory_decay_prior(const char* kind, int raw_days, int64_t hit_count);
int64_t ai_memory_parse_expires_ts(const char* expires_at);
void    ai_memory_compute_idf(const csilk_json_t*      list,
                              const mem_query_token_t* qtoks,
                              size_t                   qtok_cnt,
                              double*                  out_idf);
int     ai_memory_score_lexical(const char*              safe_title,
                                const char*              safe_key,
                                const char*              safe_content,
                                const mem_query_token_t* qtoks,
                                const double*            idf,
                                size_t                   qtok_cnt,
                                bool*                    out_lex_hit);

#ifdef __cplusplus
}
#endif

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MERGE_MAX_ITEMS 128
#define MERGE_MAX_CLUSTERS_PER_RUN 10
#define MERGE_VEC_COS_THRESHOLD 0.88f
#define MERGE_LEX_CLUSTER_THRESHOLD 0.75
#define MERGE_LEX_RULE_ONLY_THRESHOLD 0.88

typedef struct {
    int64_t id;
    int64_t ledger_id;
    int64_t linked_entity_id;
    int64_t hit_count;
    bool    is_user;
    bool    has_expiry;
    char    kind[16];
    char    entity_type[24];
    char    expires_at[32];
    char    updated_at[32];
    char    title[200];
    char    content[960];
    char    embed_text[1200];
} merge_item_t;

bool mf_memory_merge_can_use_llm(void);

bool mf_memory_merge_cluster_is_rule_only(const merge_item_t* items,
                                          const int*          members,
                                          int                 mcnt,
                                          int                 primary_idx);

bool mf_memory_merge_try_llm_synthesize(const merge_item_t* items,
                                        const int*          members,
                                        int                 mcnt,
                                        char*               out_title,
                                        size_t              t_sz,
                                        char*               out_content,
                                        size_t              c_sz);

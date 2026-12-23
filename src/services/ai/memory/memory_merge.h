/**
 * @file memory_merge.h
 * @brief Two-channel similarity clustering and tiered auto-merge for existing long-term memories
 */
#pragma once
#include "common/pool_fwd.h"

#include "csilk/csilk.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*mf_memory_merge_llm_test_fn_t)(const char* prompt,
                                             char*       out_json,
                                             size_t      out_json_sz,
                                             void*       user_data);

void mf_memory_merge_set_llm_test_fn(mf_memory_merge_llm_test_fn_t fn, void* user_data);

/**
 * @brief Cluster and tiered-auto-merge existing active unlocked memories of a user by bucket
 * @param pool             database connection pool
 * @param user_id          target user ID
 * @param dry_run          when true only outputs a preview, no DB writes, no Outbox enqueue, no LLM calls
 * @param out_clusters     number of output merge clusters (may be NULL)
 * @param out_archived_cnt number of merged/archived entries (may be NULL)
 * @param archived_ids     when non-NULL appends archived merged entry IDs
 * @param merges_arr       when non-NULL appends per-cluster merge summary objects
 * @return 0 on success, -1 on parameter or persistence error
 */
int mf_memory_merge_run_for_user(csilk_db_pool_t*         pool,
                                 int64_t       user_id,
                                 bool          dry_run,
                                 int*          out_clusters,
                                 int*          out_archived_cnt,
                                 csilk_json_t* archived_ids,
                                 csilk_json_t* merges_arr);

#ifdef __cplusplus
}
#endif

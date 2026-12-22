/**
 * @file memory_merge.h
 * @brief 存量长期记忆双通道相似聚类与分级自动合并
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
 * @brief 对用户活跃且未锁定的存量记忆按桶做相似聚类并分级自动合并
 * @param pool             数据库连接池
 * @param user_id          目标用户 ID
 * @param dry_run          true 时只输出预览结果，不写库、不入队 Outbox、不调 LLM
 * @param out_clusters     输出的合并簇数量（可为 NULL）
 * @param out_archived_cnt 输出的被合并归档条目数量（可为 NULL）
 * @param archived_ids     非 NULL 时追加被合并归档的条目 ID
 * @param merges_arr       非 NULL 时追加每簇合并摘要对象
 * @return 0 成功，-1 参数或持久化错误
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

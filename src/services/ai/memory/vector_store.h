/**
 * @file vector_store.h
 * @brief 外部向量数据库统一抽象接口（支持 Qdrant 与单测 Mock 注入）
 */
#pragma once

#include "common/ai_config.h"
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int64_t id;
    float   score;
    char    kind[24];
    char    memory_key[80];
    int64_t ledger_id;
    int64_t session_id;
} mf_vector_hit_t;

typedef struct {
    int (*health_check)(const ai_vector_config_t* cfg, char* err_buf, size_t err_sz);
    int (*ensure_collection)(const ai_vector_config_t* cfg,
                             size_t                    dim,
                             char*                     err_buf,
                             size_t                    err_sz);
    int (*upsert_point)(const ai_vector_config_t* cfg,
                        int64_t                   point_id,
                        const float*              vec,
                        size_t                    dim,
                        const csilk_json_t*       payload,
                        char*                     err_buf,
                        size_t                    err_sz);
    int (*delete_point)(const ai_vector_config_t* cfg,
                        int64_t                   point_id,
                        char*                     err_buf,
                        size_t                    err_sz);
    int (*delete_by_user)(const ai_vector_config_t* cfg,
                          int64_t                   user_id,
                          char*                     err_buf,
                          size_t                    err_sz);
    int (*search_filtered)(const ai_vector_config_t* cfg,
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
                           size_t                    err_sz);
    int (*get_collection_dim)(const ai_vector_config_t* cfg,
                              size_t*                   out_dim,
                              char*                     err_buf,
                              size_t                    err_sz);
    int (*upsert_points_batch)(const ai_vector_config_t*  cfg,
                               const int64_t*             point_ids,
                               const float* const*        vecs,
                               size_t                     count,
                               size_t                     dim,
                               const csilk_json_t* const* payloads,
                               char*                      err_buf,
                               size_t                     err_sz);
    int (*delete_collection)(const ai_vector_config_t* cfg, char* err_buf, size_t err_sz);
    int (*search_sessions)(const ai_vector_config_t* cfg,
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
                           size_t                    err_sz);
} mf_vector_store_ops_t;

/**
 * @brief 注册/清除测试用向量库 Mock（传 NULL 恢复真实 Qdrant 适配器）
 */
void mf_vector_store_set_mock(const mf_vector_store_ops_t* mock_ops);

/**
 * @brief 判断向量库配置是否已启用（driver == "qdrant" 且 endpoint 非空）
 */
bool mf_vector_store_is_enabled(const ai_vector_config_t* cfg);

int mf_vector_store_health_check(const ai_vector_config_t* cfg, char* err_buf, size_t err_sz);

int mf_vector_store_ensure_collection(const ai_vector_config_t* cfg,
                                      size_t                    dim,
                                      char*                     err_buf,
                                      size_t                    err_sz);

int mf_vector_store_upsert_point(const ai_vector_config_t* cfg,
                                 int64_t                   point_id,
                                 const float*              vec,
                                 size_t                    dim,
                                 const csilk_json_t*       payload,
                                 char*                     err_buf,
                                 size_t                    err_sz);

int mf_vector_store_delete_point(const ai_vector_config_t* cfg,
                                 int64_t                   point_id,
                                 char*                     err_buf,
                                 size_t                    err_sz);

int mf_vector_store_delete_by_user(const ai_vector_config_t* cfg,
                                   int64_t                   user_id,
                                   char*                     err_buf,
                                   size_t                    err_sz);

int mf_vector_store_search_filtered(const ai_vector_config_t* cfg,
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
                                    size_t                    err_sz);

int mf_vector_store_get_collection_dim(const ai_vector_config_t* cfg,
                                       size_t*                   out_dim,
                                       char*                     err_buf,
                                       size_t                    err_sz);

int mf_vector_store_upsert_points_batch(const ai_vector_config_t*  cfg,
                                        const int64_t*             point_ids,
                                        const float* const*        vecs,
                                        size_t                     count,
                                        size_t                     dim,
                                        const csilk_json_t* const* payloads,
                                        char*                      err_buf,
                                        size_t                     err_sz);

int mf_vector_store_delete_collection(const ai_vector_config_t* cfg, char* err_buf, size_t err_sz);

int mf_vector_store_search_sessions(const ai_vector_config_t* cfg,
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
                                    size_t                    err_sz);

void mf_vector_store_thread_curl_init(void);
void mf_vector_store_thread_curl_cleanup(void);

#ifdef __cplusplus
}
#endif

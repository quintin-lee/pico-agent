/**
 * @file qdrant_internal.h
 * @brief Qdrant 适配器内部 HTTP、Collection 元数据缓存与 JSON 构造辅助函数
 */
#pragma once

#include "common/ai_config.h"
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void qdrant_set_err(char* buf, size_t sz, const char* msg);

const char* qdrant_eff_collection(const ai_vector_config_t* cfg);

int qdrant_http_req(const ai_vector_config_t* cfg,
                    const char*               method,
                    const char*               path,
                    const char*               body_json,
                    long                      timeout_ms,
                    long*                     out_http_code,
                    char**                    out_resp,
                    char*                     err_buf,
                    size_t                    err_sz);

size_t qdrant_parse_collection_dim(const char* resp);

void qdrant_col_cache_store(const ai_vector_config_t* cfg, const char* col, size_t dim);

bool qdrant_col_cache_lookup(const ai_vector_config_t* cfg, const char* col, size_t* out_dim);

void qdrant_col_cache_invalidate(const ai_vector_config_t* cfg, const char* col);

/* 线程局部中止开关：停机路径在 worker 线程内 set(true) 后，进行中的 qdrant
 * curl 传输会在下一次 XFERINFO 回调点返回非零从而被立即中断。 */
int mf_qdrant_thread_abort_set(bool abort_requested);

csilk_json_t* qdrant_float_vec_to_json(const float* vec, size_t dim);

void qdrant_append_match_int(csilk_json_t* arr, const char* key, int64_t val);

void qdrant_append_match_str(csilk_json_t* arr, const char* key, const char* val);

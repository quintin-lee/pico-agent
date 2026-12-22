/**
 * @file embedding_cache.h
 * @brief 查询向量进程内 LRU 缓存与 Embedding 端点连续失败熔断器
 */
#pragma once

#include "services/ai/memory/embedding_client.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 重置查询向量 LRU 缓存与熔断器状态（测试隔离用）
 */
void ai_embedding_cache_reset(void);

/**
 * @brief 查找查询向量缓存（命中时拷贝输出 float*，调用方负责 free）
 */
bool ai_embedding_cache_lookup(const ai_embedding_endpoint_t* ep,
                               const char*                    input_type,
                               const char*                    text,
                               float**                        out_vec,
                               size_t*                        out_dim);

/**
 * @brief 写入查询向量缓存（LRU 256 槽位，TTL 1800s）
 */
void ai_embedding_cache_store(const ai_embedding_endpoint_t* ep,
                              const char*                    input_type,
                              const char*                    text,
                              const float*                   vec,
                              size_t                         dim);

/**
 * @brief 检查指定端点是否允许发起请求（连续失败>=3次则熔断60s）
 */
bool ai_embedding_cb_allow(const ai_embedding_endpoint_t* ep);

/**
 * @brief 记录端点请求成功，复位连续失败计数
 */
void ai_embedding_cb_record_success(const ai_embedding_endpoint_t* ep);

/**
 * @brief 记录端点请求失败，累计达到阈值后打开熔断窗口
 */
void ai_embedding_cb_record_failure(const ai_embedding_endpoint_t* ep);

#ifdef __cplusplus
}
#endif

/**
 * @file embedding_cache.h
 * @brief In-process LRU cache for query embeddings and consecutive-failure circuit breaker for Embedding endpoints
 */
#pragma once

#include "services/ai/memory/embedding_client.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Reset the query embedding LRU cache and circuit breaker state (for test isolation)
 */
void ai_embedding_cache_reset(void);

/**
 * @brief Look up the query embedding cache (on hit copies out float*, caller must free)
 */
bool ai_embedding_cache_lookup(const ai_embedding_endpoint_t* ep,
                               const char*                    input_type,
                               const char*                    text,
                               float**                        out_vec,
                               size_t*                        out_dim);

/**
 * @brief Write to the query embedding cache (LRU 256 slots, TTL 1800s)
 */
void ai_embedding_cache_store(const ai_embedding_endpoint_t* ep,
                              const char*                    input_type,
                              const char*                    text,
                              const float*                   vec,
                              size_t                         dim);

/**
 * @brief Check whether a request may be sent to an endpoint (>=3 consecutive failures opens the circuit for 60s)
 */
bool ai_embedding_cb_allow(const ai_embedding_endpoint_t* ep);

/**
 * @brief Record a successful endpoint request and reset the consecutive failure counter
 */
void ai_embedding_cb_record_success(const ai_embedding_endpoint_t* ep);

/**
 * @brief Record a failed endpoint request and open the circuit window once the threshold is reached
 */
void ai_embedding_cb_record_failure(const ai_embedding_endpoint_t* ep);

#ifdef __cplusplus
}
#endif

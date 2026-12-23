/**
 * @file embedding_client.h
 * @brief OpenAI-compatible /embeddings client (supports local Ollama/TEI and cloud APIs, with privacy guards and unit-test hooks)
 */
#pragma once

#include "common/ai_config.h"
#include "services/ai/tools/mask.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char base_url[512];
    char api_key[512];
    char model[128];
    char provider_id[64];
    char driver[32];
    bool is_local;
    bool configured;
} ai_embedding_endpoint_t;

typedef int (*ai_embedding_test_fn_t)(const char* text,
                                      float**     out_vec,
                                      size_t*     out_dim,
                                      void*       user_data);

/**
 * @brief Register/clear the Embedding hook for tests (pass NULL to restore real HTTP requests)
 */
void ai_embedding_set_test_fn(ai_embedding_test_fn_t fn, void* user_data);

/**
 * @brief Check whether a given Embedding endpoint is a trusted local/internal environment (with explicit driver support)
 */
bool ai_embedding_is_local_endpoint_ex(const char* base_url,
                                      const char* provider_id,
                                      const char* explicit_driver);

/**
 * @brief Check whether a given Embedding endpoint is a trusted local/internal environment
 */
bool ai_embedding_is_local_endpoint(const char* base_url, const char* provider_id);

/**
 * @brief Resolve the effective Embedding endpoint config (env vars > vector config > provider fallback)
 */
void ai_embedding_resolve_endpoint(const ai_config_t*        cfg,
                                   const ai_vector_config_t* vcfg,
                                   ai_embedding_endpoint_t*  out);

/**
 * @brief Privacy mode check: RATIO_ONLY forbids sending unredacted raw text to a non-local cloud Embedding service
 */
bool ai_embedding_allowed_for_privacy(ai_privacy_mode_t              mode,
                                      const ai_embedding_endpoint_t* ep);

/**
 * @brief Normalize an Embedding request URL (add missing /v1, strip /chat/completions or /messages suffix and append /embeddings)
 */
void ai_embedding_build_url(const char* base_url, char* url_out, size_t url_cap);

/**
 * @brief Check whether an endpoint/model needs NVIDIA NIM asymmetric retrieval fields (input_type / truncate)
 */
bool ai_embedding_needs_nvidia_input_type(const char* base_url, const char* model);

/**
 * @brief Format an upstream HTTP error (extract error.message / detail / message / title from JSON, truncate and sanitize newlines)
 */
void ai_embedding_format_http_error(long        http_code,
                                    const char* resp_body,
                                    char*       err_buf,
                                    size_t      err_sz);

/* Thread-local 'transfer abort' switch: set to true by shutdown/cancellation paths inside a worker thread,
 * so an in-flight embedding curl transfer aborts immediately at the next XFERINFO callback.
 * Declared in embedding_internal.h, implemented in embedding_http.c. */
void ai_embedding_abort_set(bool abort_requested);
bool ai_embedding_abort_get(void);

/**
 * @brief Generate the vector representation of a single text, with optional explicit input_type ("query" / "passage"; caller frees *out_vec)
 * @return 0 on success, -1 on failure (reason written to err_buf)
 */
int ai_embedding_generate_ex(const ai_embedding_endpoint_t* ep,
                             const char*                    text,
                             const char*                    input_type,
                             int                            timeout_ms,
                             float**                        out_vec,
                             size_t*                        out_dim,
                             char*                          err_buf,
                             size_t                         err_sz);

/**
 * @brief Generate the vector representation of a single text (default input_type = "passage"; caller frees *out_vec)
 * @return 0 on success, -1 on failure (reason written to err_buf)
 */
int ai_embedding_generate(const ai_embedding_endpoint_t* ep,
                          const char*                    text,
                          int                            timeout_ms,
                          float**                        out_vec,
                          size_t*                        out_dim,
                          char*                          err_buf,
                          size_t                         err_sz);

/**
 * @brief Clear sensitive secrets in ai_embedding_endpoint_t
 */
void ai_embedding_endpoint_clear(ai_embedding_endpoint_t* ep);

/**
 * @brief Generate vectors for a batch of texts (single HTTP POST, aligned by data[].index; caller frees (*out_vecs)[i] and *out_vecs)
 * @return 0 on success, -1 on failure (reason written to err_buf)
 */
int ai_embedding_generate_batch(const ai_embedding_endpoint_t* ep,
                                const char* const*             texts,
                                size_t                         count,
                                const char*                    input_type,
                                int                            timeout_ms,
                                float***                       out_vecs,
                                size_t*                        out_dim,
                                char*                          err_buf,
                                size_t                         err_sz);

void ai_embedding_thread_curl_init(void);
void ai_embedding_thread_curl_cleanup(void);

#ifdef __cplusplus
}
#endif

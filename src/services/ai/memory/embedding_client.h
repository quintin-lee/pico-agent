/**
 * @file embedding_client.h
 * @brief OpenAI 兼容 /embeddings 客户端（支持本地 Ollama/TEI 与云端 API，含隐私护栏与单测钩子）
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
 * @brief 注册/清除测试用 Embedding 钩子（传 NULL 恢复真实 HTTP 请求）
 */
void ai_embedding_set_test_fn(ai_embedding_test_fn_t fn, void* user_data);

/**
 * @brief 判断给定 Embedding 端点是否属于本地/内网可信环境（支持显式 driver）
 */
bool ai_embedding_is_local_endpoint_ex(const char* base_url,
                                      const char* provider_id,
                                      const char* explicit_driver);

/**
 * @brief 判断给定 Embedding 端点是否属于本地/内网可信环境
 */
bool ai_embedding_is_local_endpoint(const char* base_url, const char* provider_id);

/**
 * @brief 解析生效的 Embedding 端点配置（环境变量 > vector 配置 > provider 回退）
 */
void ai_embedding_resolve_endpoint(const ai_config_t*        cfg,
                                   const ai_vector_config_t* vcfg,
                                   ai_embedding_endpoint_t*  out);

/**
 * @brief 隐私模式校验：RATIO_ONLY 模式下禁止将未脱敏原文发往非本地云端 Embedding 服务
 */
bool ai_embedding_allowed_for_privacy(ai_privacy_mode_t              mode,
                                      const ai_embedding_endpoint_t* ep);

/**
 * @brief 规范化 Embedding 请求 URL（补全缺少的 /v1、剥离 /chat/completions 或 /messages 后缀并拼接 /embeddings）
 */
void ai_embedding_build_url(const char* base_url, char* url_out, size_t url_cap);

/**
 * @brief 判断给定端点/模型是否需要 NVIDIA NIM 非对称检索字段 (input_type / truncate)
 */
bool ai_embedding_needs_nvidia_input_type(const char* base_url, const char* model);

/**
 * @brief 格式化上游 HTTP 错误（提取 JSON 中的 error.message / detail / message / title，截断并清洗换行）
 */
void ai_embedding_format_http_error(long        http_code,
                                    const char* resp_body,
                                    char*       err_buf,
                                    size_t      err_sz);

/* 线程局部「传输中止」开关：供停机/取消路径在 worker 线程内 set(true)，
 * 使进行中的 embedding curl 传输在下一个 XFERINFO 回调点立即中断。
 * 声明定义于 embedding_internal.h，实现于 embedding_http.c。 */
void ai_embedding_abort_set(bool abort_requested);
bool ai_embedding_abort_get(void);

/**
 * @brief 生成单段文本的向量表示，支持显式指定 input_type（"query" / "passage"，调用方负责 free(*out_vec)）
 * @return 0 成功，-1 失败（err_buf 写入原因）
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
 * @brief 生成单段文本的向量表示（默认 input_type = "passage"，调用方负责 free(*out_vec)）
 * @return 0 成功，-1 失败（err_buf 写入原因）
 */
int ai_embedding_generate(const ai_embedding_endpoint_t* ep,
                          const char*                    text,
                          int                            timeout_ms,
                          float**                        out_vec,
                          size_t*                        out_dim,
                          char*                          err_buf,
                          size_t                         err_sz);

/**
 * @brief 清理 ai_embedding_endpoint_t 中的敏感密钥
 */
void ai_embedding_endpoint_clear(ai_embedding_endpoint_t* ep);

/**
 * @brief 批量生成文本向量（单次 HTTP POST，按 data[].index 对齐；调用方释放 (*out_vecs)[i] 及 *out_vecs）
 * @return 0 成功，-1 失败（err_buf 写入原因）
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

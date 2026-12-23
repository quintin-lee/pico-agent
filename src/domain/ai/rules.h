#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/**
 * @brief Validate and normalize a session title
 */
int mf_ai_rule_validate_session_title(
    const char* title, char* out_title, size_t out_cap, char* err_buf, size_t err_len);

/**
 * @brief Constrain the context window turn count to the safe legal range [5, 100]
 */
int mf_ai_rule_clamp_context_size(int requested_size);

/**
 * @brief Compute model inference cost from per-million-token unit prices (USD/CNY)
 */
int mf_ai_rule_calculate_token_cost(int64_t prompt_tokens,
                                    int64_t completion_tokens,
                                    double  prompt_unit_price,
                                    double  completion_unit_price,
                                    double* out_cost);

/**
 * @brief Compute token cost with Prompt Cache discount (USD)
 */
int mf_ai_rule_calculate_token_cost_ex(int64_t prompt_tokens,
                                       int64_t cached_tokens,
                                       int64_t completion_tokens,
                                       double  prompt_unit_price,
                                       double  cached_prompt_unit_price,
                                       double  completion_unit_price,
                                       double* out_cost);

/**
 * @brief Return the model's default cache-hit input unit price factor (relative to prompt_unit_price)
 */
double mf_ai_rule_cached_input_multiplier(const char* model, const char* driver);
/**
 * @brief Resolve the effective per-million-token price (USD) for a provider/model
 *
 * When no config override is present, falls back to the default price table (consistent with existing trace estimation):
 * gpt-4o 2.50/10.00, gpt-4o-mini 0.15/0.60, deepseek 0.14/0.28,
 * qwen 0.20/0.60, ollama 0/0, others 0.50/1.50.
 * Configured prices (provider_in / provider_out, both pointers to 'USD per million tokens' unit prices) override
 * the default table per side: when >0 that side uses the configured price, when <=0 or the pointer is NULL that side
 * keeps the default table value; thus only one side may be configured. Any negative input value is invalid.
 *
 * @param provider provider identifier (may be NULL)
 * @param model model name (may be NULL)
 * @param provider_in pointer to ai.json configured input price (may be NULL)
 * @param provider_out pointer to ai.json configured output price (may be NULL)
 * @param out_in [out] effective input price (USD per million tokens)
 * @param out_out [out] effective output price
 * @return 0 on success; -1 on invalid parameters (out NULL, or negative configured price)
 */
int mf_ai_rule_model_prices(const char*   provider,
                            const char*   model,
                            const double* provider_in,
                            const double* provider_out,
                            double*       out_in,
                            double*       out_out);

/**
 * @brief Validate that an AI provider identifier is legal and safe
 */
bool mf_ai_rule_is_safe_provider(const char* provider_id);

/**
 * @brief Validate the URL legality and SSRF safety of an AI fetch target
 * Rules: must start with http:// or https://; length <= max_len (default 4096);
 *        host must not be private/loopback (localhost/127./10./172.16-31./192.168./169.254./::1/0.0.0.0).
 */
bool mf_ai_rule_validate_url(const char* url, size_t max_len);

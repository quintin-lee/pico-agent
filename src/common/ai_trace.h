#pragma once

/**
 * @file ai_trace.h
 * @brief AI conversation full-chain tracing (Trace), performance metrics and cost auditing interface
 *
 * Captures and records detailed lifecycle metrics for a single AI chat or workflow call, including:
 * input message/system prompt serialization, time to first token (TTFT), total response latency, estimated and exact token usage,
 * throughput (tokens/s), model API cost accounting, tool call spans and database persistence.
 */

#include "csilk/csilk.h"
#include "common/db.h"
#include <stdint.h>
#include <time.h>

/**
 * @struct ai_trace_t
 * @brief Full-chain trace context for a single AI request
 */
typedef struct {
    int64_t id;                /**< primary key ID of the trace record in the database */
    int64_t user_id;           /**< user ID that initiated the request */
    int64_t session_id;        /**< associated AI conversation session ID */
    char    provider[64];      /**< selected AI provider identifier (e.g. "openai", "deepseek") */
    char    model[128];        /**< selected model name (e.g. "deepseek-chat", "gpt-4o") */
    char*   input_messages;    /**< heap string: JSON serialization of input context message list */
    char*   output_content;    /**< heap string: complete generated reply content */
    size_t  output_len;        /**< current output content length in bytes (O(1) access) */
    size_t  output_cap;        /**< allocated capacity of the current output buffer (including trailing '\0') */
    char*   system_prompt;     /**< heap string: system prompt used */
    int     prompt_tokens;     /**< token count consumed by the input prompt */
    int     cached_tokens;     /**< number of cache-hit input tokens */
    int     completion_tokens; /**< token count consumed by generated content */
    int     reasoning_tokens;  /**< reasoning token count */
    int     total_tokens;      /**< total tokens consumed (prompt + completion) */
    long    latency_ms;        /**< total elapsed time from request start to finish (milliseconds) */
    long    first_token_ms;    /**< time to first token (TTFT) latency (milliseconds) */
    double  tokens_per_sec;    /**< model streaming output throughput (tokens per second) */
    double  cost_usd;          /**< estimated cost of this call (USD) */
    double price_in_per_m; /**< configured input price per million tokens (USD); 0=unconfigured, cost falls back to default table */
    double
        price_out_per_m;   /**< configured output price per million tokens (USD); 0=unconfigured, cost falls back to default table */
    double          temperature;      /**< sampling temperature parameter */
    int             max_tokens;       /**< maximum generated token limit */
    double          top_p;            /**< nucleus sampling top_p parameter */
    char            status[32];       /**< request completion status ("ok", "error") */
    char            finish_reason[24]; /**< finish reason */
    char*           error_message;    /**< heap string: detailed error information when an error occurred */
    char*           metadata;         /**< heap string: extended metadata JSON string */
    struct timespec t_start;          /**< monotonic clock timestamp at request start */
    struct timespec t_first_token;    /**< monotonic clock timestamp when the first streaming chunk arrived */
    struct timespec t_end;            /**< monotonic clock timestamp at request finish */
    int64_t         start_unix_ns;    /**< wall-clock Unix nanoseconds at request start */
    int64_t         end_unix_ns;      /**< wall-clock Unix nanoseconds at request finish */
    int             has_first_token;  /**< flag indicating whether first-token arrival has been recorded */
    long            accumulated_len;  /**< cumulative received output character length */
    char            tool_spans[3072]; /**< fixed buffer: JSON array string of tool function call spans */
} ai_trace_t;

/**
 * @brief Initialize the AI trace context
 *
 * Zeroes the struct, allocates initial heap strings and records the start timestamp (CLOCK_MONOTONIC).
 *
 * @param[out] t trace struct pointer to initialize, must not be NULL
 * @param[in] user_id user ID
 * @param[in] session_id session ID
 *
 * @note Memory ownership: after initialization the struct contains heap pointers and must be released with ai_trace_free().
 */
void ai_trace_init(ai_trace_t* t, int64_t user_id, int64_t session_id);

/**
 * @brief Set the provider and model name for this call
 *
 * @param[in,out] t trace context pointer
 * @param[in] provider provider code (e.g. "deepseek")
 * @param[in] model model code (e.g. "deepseek-chat")
 */
void ai_trace_set_provider(ai_trace_t* t, const char* provider, const char* model);

/**
 * @brief Set inference model hyperparameters
 *
 * @param[in,out] t trace context pointer
 * @param[in] temperature sampling temperature (0.0 ~ 2.0)
 * @param[in] max_tokens maximum tokens to generate
 * @param[in] top_p nucleus sampling ratio (0.0 ~ 1.0)
 */
void ai_trace_set_params(ai_trace_t* t, double temperature, int max_tokens, double top_p);

/**
 * @brief Set the system prompt for the current call (System Prompt)
 *
 * @param[in,out] t trace context pointer
 * @param[in] prompt system prompt text
 */
void ai_trace_set_system_prompt(ai_trace_t* t, const char* prompt);

/**
 * @brief Set the effective price per million tokens (USD)
 *
 * Resolved by the runtime caller (ai.json provider config price takes precedence, default price table fallback) and injected explicitly,
 * cost is calculated accordingly; stays 0 if not called, falling back to the built-in table matched by model/provider.
 *
 * @param[in,out] t trace context pointer
 * @param[in] in_per_m input price (USD per million tokens)
 * @param[in] out_per_m output price (USD per million tokens)
 */
void ai_trace_set_price(ai_trace_t* t, double in_per_m, double out_per_m);

/**
 * @brief Serialize the input conversation message list and record it in the trace context
 *
 * @param[in,out] t trace context pointer
 * @param[in] messages_array JSON array pointer containing history and current messages
 */
void ai_trace_serialize_messages(ai_trace_t* t, csilk_json_t* messages_array);

/**
 * @brief Append a content chunk from the model's streaming response
 *
 * Automatically reallocs to grow capacity and appends the chunk to the end of output_content.
 *
 * @param[in,out] t trace context pointer
 * @param[in] chunk text fragment received in this streaming chunk
 */
void ai_trace_append_output(ai_trace_t* t, const char* chunk);

/**
 * @brief Record the arrival of the first generated token (TTFT)
 *
 * Called once when the first streaming chunk arrives; computes the millisecond difference from t_start.
 *
 * @param[in,out] t trace context pointer
 */
void ai_trace_record_first_token(ai_trace_t* t);

/**
 * @brief Heuristically estimate token count from text content
 *
 * Rule: classification by character encoding, ASCII characters at ~3.5 chars/token, CJK multibyte characters at ~1.2 chars/token.
 *
 * @param[in] text text string to estimate
 *
 * @return int estimated token count
 */
int ai_estimate_tokens_from_text(const char* text);

/**
 * @brief Account for and record token consumption and estimated cost (USD)
 *
 * If the passed prompt_tokens / completion_tokens are 0, automatically calls ai_estimate_tokens_from_text for estimation.
 * Computes total cost based on per-million-token prices for the model category (GPT-4o, DeepSeek, Qwen, Ollama, etc.).
 *
 * @param[in,out] t trace context pointer
 * @param[in] prompt_tokens input token count returned by the server (0 if unavailable)
 * @param[in] completion_tokens output token count returned by the server (0 if unavailable)
 */
void ai_trace_calculate_tokens_and_cost(ai_trace_t* t, int prompt_tokens, int completion_tokens);

/**
 * @brief Finish the trace lifecycle and compute total latency and generation rate
 *
 * Captures t_end, computes total latency latency_ms and generation rate tokens_per_sec based on effective output time.
 *
 * @param[in,out] t trace context pointer
 * @param[in] status completion status string ("ok" or "error")
 * @param[in] error error description (may be NULL on success)
 */
void ai_trace_finish(ai_trace_t* t, const char* status, const char* error);

/**
 * @brief Insert the complete trace record into the persistent database table ai_traces
 *
 * @param[in] pool database connection pool pointer
 * @param[in] t trace context pointer
 *
 * @return int64_t primary key ID of inserted record on success, -1 on failure
 */
int64_t mf_ai_trace_save(csilk_db_pool_t* pool, ai_trace_t* t);

/**
 * @brief Free all heap memory used by the trace context
 *
 * @param[in,out] t trace context pointer
 */
void ai_trace_free(ai_trace_t* t);

/**
 * @brief Record a Function/Tool call span (Span)
 *
 * Appends tool execution metadata (tool name, latency in ms, returned byte count, success flag) as JSON to the tool_spans array.
 *
 * @param[in,out] t trace context pointer
 * @param[in] name tool function name (e.g. "get_assets", "query_transactions")
 * @param[in] latency_ms tool execution time (milliseconds)
 * @param[in] bytes byte size of the tool's JSON result
 * @param[in] ok execution status (1: success, 0: failure)
 */
void ai_trace_add_tool_span(ai_trace_t* t, const char* name, long latency_ms, size_t bytes, int ok);

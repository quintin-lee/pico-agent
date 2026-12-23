#pragma once

/**
 * @file ai_config.h
 * @brief AI provider model configuration and system prompt management interface
 *
 * Manages AI providers (ai_provider_t, supporting OpenAI, DeepSeek, Qwen, Ollama, etc.),
 * model lists, API keys, Base URLs, context conversation turn limits and the global System Prompt (ai_config_t).
 * Provides JSON serialization, file loading and saving.
 */

#include <stdint.h>

/**
 * @struct ai_provider_t
 * @brief Configuration for a single AI provider
 */
typedef struct {
    char   id[64];        /**< unique provider identifier (e.g. "openai", "deepseek", "ollama") */
    char   name[128];     /**< provider display name (e.g. "DeepSeek AI", "OpenAI") */
    char   driver[32];    /**< optional explicit driver ("openai" / "anthropic" / "ollama"); inferred from id/base_url when empty */
    char   api_key[512];  /**< API request key */
    char   base_url[512]; /**< API base URL (e.g. "https://api.deepseek.com/v1") */
    char** models;        /**< dynamic string pointer array: list of models supported by this provider */
    int    model_count;   /**< number of supported models */
    /** Optional: price per million input tokens (USD); <=0 falls back to the default price table */
    double price_input; /**< input price (USD/1M tokens), ai.json "price_input" */
    /** Optional: price per million output tokens (USD); <=0 falls back to the default price table */
    double price_output; /**< output price (USD/1M tokens), ai.json "price_output" */
} ai_provider_t;

/**
 * @struct ai_vector_config_t
 * @brief External vector database and Embedding service configuration
 */
typedef struct {
    char driver[32];              /**< vector engine driver: "none" (disabled by default) or "qdrant" */
    char endpoint[512];           /**< vector service address (e.g. "http://qdrant:6333") */
    char api_key[512];            /**< vector service API key (optional) */
    char collection[128];         /**< vector collection name (default "pico_agent_memories") */
    char embedding_provider[64];  /**< reuse an existing provider ID (e.g. "ollama" / "openai", optional) */
    char embedding_base_url[512]; /**< custom Embedding service Base URL (e.g. http://ollama:11434/v1) */
    char embedding_api_key[512];  /**< custom Embedding API key (optional) */
    char embedding_model[128];    /**< Embedding model name (e.g. bge-m3 / text-embedding-3-small) */
    int  embedding_dim;           /**< vector dimension (0 means auto-detect from the first returned vector) */
} ai_vector_config_t;

/**
 * @struct ai_config_t
 * @brief Global AI module configuration model
 */
typedef struct {
    ai_provider_t*     providers;            /**< dynamic array: configured AI provider list */
    int                provider_count;       /**< total number of providers */
    char               default_provider[64]; /**< default selected provider ID */
    char               default_model[128];   /**< default selected model identifier */
    int                context_size;         /**< maximum number of conversation history messages carried in context (default 20) */
    char               system_prompt[2048];  /**< global system prompt preset */
    char               privacy_mode[32];     /**< data privacy/redaction mode: full / quantized / ratio_only */
    ai_vector_config_t vector;               /**< external vector store and Embedding configuration */
} ai_config_t;

/**
 * @brief Compute the effective vector configuration combining environment variables (PICO_AGENT_VECTOR_* / PICO_AGENT_EMBEDDING_*)
 */
void ai_vector_config_resolve_effective(const ai_vector_config_t* base, ai_vector_config_t* out);

/**
 * @brief Deserialize and load AI configuration from a JSON string
 *
 * Parses the JSON string and dynamically allocates memory for providers and their models arrays.
 *
 * @param[in] json JSON string containing AI configuration, must not be NULL
 * @param[out] out ai_config_t struct to receive the deserialized result
 *
 * @return int status code
 * @retval 0 parsing succeeded
 * @retval -1 parsing failed (JSON syntax error or memory allocation failure)
 *
 * @note Memory ownership: on success, out contains dynamically allocated memory and must be released with ai_config_free().
 * @note Thread safety: pure data parsing, thread-safe.
 */
int ai_config_load_json(const char* json, ai_config_t* out);

/**
 * @brief Read and load an AI configuration file from a filesystem path
 *
 * @param[in] path config file path (e.g. "config/ai.json")
 * @param[out] out ai_config_t struct to receive the loaded result
 *
 * @return int status code
 * @retval 0 loaded successfully
 * @retval -1 failed to open the file or parse its content
 *
 * @note Memory ownership: release dynamically allocated memory with ai_config_free() on success.
 */
int ai_config_load(const char* path, ai_config_t* out);

/**
 * @brief Persist the current AI configuration as a JSON file
 *
 * Automatically creates parent directories and serializes ai_config_t as formatted JSON into the target file.
 *
 * @param[in] path target output file path
 * @param[in] cfg AI configuration struct to save, must not be NULL
 *
 * @return int status code
 * @retval 0 saved successfully
 * @retval -1 serialization failed or file not writable
 *
 * @note Thread safety: non-atomic file write.
 */
int ai_config_save(const char* path, const ai_config_t* cfg);

/**
 * @brief Free all heap memory dynamically allocated inside an ai_config_t struct
 *
 * Iterates over all providers to free their models string arrays and the providers array itself.
 *
 * @param[in,out] cfg AI configuration struct to free, may be NULL
 */
void ai_config_free(ai_config_t* cfg);

/**
 * @brief Look up a provider config pointer by provider ID
 *
 * @param[in] cfg AI configuration struct pointer
 * @param[in] provider_id provider ID to find (e.g. "openai")
 *
 * @return ai_provider_t* matching provider pointer, or NULL if not found
 *
 * @note Memory ownership: returns a pointer into cfg's internal array whose lifetime is tied to cfg.
 * @note Thread safety: read-only lookup, thread-safe.
 */
ai_provider_t* ai_config_find_provider(const ai_config_t* cfg, const char* provider_id);

/**
 * @brief Get the pointer to the currently selected default provider
 *
 * Internally calls ai_config_find_provider(cfg, cfg->default_provider).
 *
 * @param[in] cfg AI configuration struct pointer
 *
 * @return ai_provider_t* default provider pointer, or NULL if unconfigured or not found
 *
 * @note Memory ownership: lifetime tied to cfg.
 */
ai_provider_t* ai_config_default_provider(const ai_config_t* cfg);

#pragma once
#include "common/ai_config.h"
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Query the provider configuration corresponding to a provider id
 */
const ai_provider_t* ai_model_find_provider(const ai_config_t* cfg, const char* provider_id);

/**
 * @brief Normalize and validate an explicit AI driver name ("openai" / "anthropic" / "ollama" / "auto")
 * @return normalized static string pointer; "auto" means clear old value and re-infer from provider id / base_url;
 *         NULL/empty or unknown value returns NULL
 */
const char* ai_provider_normalize_driver(const char* driver);

/**
 * @brief Resolve the underlying csilk AI driver name ("ollama" / "anthropic" / "openai") from provider_id and base_url
 */
const char* ai_model_resolve_driver(const char* provider_id, const char* base_url);

/**
 * @brief Prefer an explicit driver declaration ("auto" equivalent to missing), otherwise fall back to provider_id/base_url inference
 */
const char* ai_model_resolve_driver_ex(const char* explicit_driver,
                                       const char* provider_id,
                                       const char* base_url);

/**
 * @brief Resolve the underlying csilk AI driver name of an ai_provider_t (prefer prov->driver, fall back to inference when unset)
 */
const char* ai_provider_resolve_driver(const ai_provider_t* provider);

/**
 * @brief Build the chat completions endpoint URL for a given provider
 */
int ai_model_build_chat_url(const ai_provider_t* provider, char* out_url, size_t sz);

/**
 * @brief Test connectivity to a given provider and model
 */
int
ai_model_test_provider(const ai_provider_t* provider, const char* model, char* out_msg, size_t sz);

/**
 * @brief Resolve a provider's effective API key (prefer provider->api_key, supporting ${ENV_VAR} references,
 *        falling back to config_secret_get("AI_API_KEY") when empty or a placeholder)
 * @return 0 non-empty key read successfully, -1 unconfigured (caller must explicit_bzero out_buf after use)
 */
int ai_provider_resolve_api_key(const ai_provider_t* provider, char* out_buf, size_t out_sz);

/**
 * @brief Set the default allow_local policy when the current process runs as a local runtime (cli/exec/app-server/mcp-server)
 *
 * Must not be called in remote serve mode (keeps default false). Explicit env var PICO_AGENT_AI_ALLOW_LOCAL takes precedence.
 */
void ai_provider_set_local_runtime_default(bool allow_local);

/**
 * @brief Check whether the current AI driver is allowed to access loopback/private addresses
 *
 * Priority:
 *   1. ollama driver always allowed;
 *   2. explicit env var PICO_AGENT_AI_ALLOW_LOCAL ("1" or case-insensitive "true" -> true, other non-empty values like "0" -> false);
 *   3. local runtime default set by ai_provider_set_local_runtime_default() (default false).
 */
bool ai_provider_allow_local(const char* driver_name);

/**
 * @brief Check whether a provider is a model instance whose resolved driver is ollama and endpoint is local/internal
 */
bool ai_provider_is_local_ollama(const ai_provider_t* provider);

#ifdef __cplusplus
}
#endif

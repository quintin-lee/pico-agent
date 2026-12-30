#pragma once

#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file secret.h
 * @brief Unified Secret Provider and secure configuration management interface
 *
 * Provides a centralized entry point for reading secrets and sensitive config, eliminating scattered getenv calls in business modules.
 * Follows a multi-level provider lookup mechanism:
 * 1. Test isolation and in-memory overrides (Test Overrides)
 * 2. External Secret Manager extension (Vault / AWS Secrets Manager / K8s Secrets)
 * 3. Environment Provider
 * 4. Filesystem Provider (File Provider, supports Docker Secrets and local credential files)
 *
 * Actively rejects weak secrets and placeholders in production.
 */

/**
 * @brief External Secret Manager callback prototype
 *
 * @param[in] key secret identifier (e.g. "JWT_SECRET", "AI_SECRET", "DB_PASSWORD")
 * @param[out] out buffer to receive the secret
 * @param[in] out_size maximum byte capacity of out
 * @return int 0 on successful lookup; -1 on miss or error
 */
typedef int (*secret_manager_fn)(const char* key, char* out, size_t out_size);

/**
 * @brief Register the unified external Secret Manager provider
 *
 * @param[in] fn callback function pointer; pass NULL to unregister the current external provider
 */
void config_secret_set_manager(secret_manager_fn fn);

/**
 * @brief Unified secret lookup (Secret Provider)
 *
 * Attempts lookup in the following order:
 * 1. In-memory test override (when in test mode or a test override is set)
 * 2. External Secret Manager callback (if registered)
 * 3. Environment variables (automatically checks PICO_AGENT_<KEY> and <KEY>)
 * 4. Filesystem Secret Provider:
 *    - first checks the file path specified by PICO_AGENT_<KEY>_FILE or <KEY>_FILE;
 *    - checks /run/secrets/<key_lower> (standard Docker / K8s Secrets path);
 *    - checks config/secrets/<key_lower> (local file credential path).
 *
 * Safety check:
 * In production mode (non-test mode), if the retrieved secret contains forbidden placeholders
 * (e.g. "change-me", "default-secret", "hard-coded-secret"),
 * it is automatically rejected with a fatal security warning to prevent starting production with a weak secret.
 *
 * @param[in] key secret identifier name (e.g. "JWT_SECRET", "AI_SECRET", "DB_PASSWORD")
 * @param[out] out buffer to receive the secret; when NULL, a thread-local static secure buffer is used
 * @param[in] out_size byte capacity of out
 * @return const char* secret string pointer (out or TLS pointer) if found and valid; NULL if missing or invalid
 */
const char* config_secret_get(const char* key, char* out, size_t out_size);

/**
 * @brief Read a generic config item (env/file/default), for business modules to replace bare getenv
 *
 * @param[in] key config key name (e.g. "CORS_ORIGIN", "ENABLE_CSRF", "PORT")
 * @param[out] out buffer to receive the config value (NULL uses TLS buffer)
 * @param[in] out_size buffer size in bytes
 * @param[in] default_val fallback default value (may be NULL)
 * @return const char* config value string
 */
const char* config_env_get(const char* key, char* out, size_t out_size, const char* default_val);

/**
 * @brief Test mode and environment isolation control
 */
void config_secret_set_test_mode(bool enabled);
bool config_secret_is_test_mode(void);
void config_secret_set_test_override(const char* key, const char* value);
void config_secret_clear_test_overrides(void);

/**
 * @brief Check whether a key's secret is validly configured and passes safety checks
 *
 * For JWT_SECRET the value must additionally be >= 32 characters so the
 * HS256 signing key carries at least 256 bits of entropy; shorter values are
 * rejected even in test mode and reported with actionable guidance.
 *
 * @param[in] key secret identifier
 * @return bool true configured and valid; false unconfigured or uses a forbidden weak secret
 */
bool config_secret_is_valid(const char* key);

#ifdef __cplusplus
}
#endif

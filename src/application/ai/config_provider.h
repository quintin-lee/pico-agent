#pragma once
#include "common/pool_fwd.h"

#include "common/ai_config.h"
#include "csilk/csilk.h"
#include "csilk/drivers/ai.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the AI configuration provider (called once at application startup)
 * @param pool database connection pool pointer (may be NULL; falls back to local config file when NULL)
 */
void ai_config_provider_init(csilk_db_pool_t* pool);

/**
 * @brief Shut down the AI configuration provider and drop the writer's snapshot reference
 */
void ai_config_provider_shutdown(void);

/**
 * @brief Hot-reload AI config (called explicitly by the use-case layer after settings_update succeeds)
 *        Atomically replaces the snapshot internally; in-flight requests continue to safely hold the old snapshot
 * @param pool database connection pool pointer
 * @return 0 on success, non-zero on failure
 */
int ai_config_provider_reload(csilk_db_pool_t* pool);

/**
 * @brief Override the current snapshot with base_url / model from environment variables only when the default
 *        provider's api_key is empty or the placeholder "REPLACE_WITH_YOUR_API_KEY" (for out-of-the-box local CLI/TUI).
 */
int ai_config_provider_apply_env_overrides(const char* base_url, const char* model);

/**
 * @brief Reader acquires the current config snapshot reference (atomic refcount +1)
 *        Caller must explicitly call ai_config_release() when done!
 * @return ai_config_t* config snapshot pointer, or NULL if not ready
 */
ai_config_t* ai_config_acquire(void);

/**
 * @brief Reader releases its config snapshot reference (atomic refcount -1; snapshot physically destroyed at zero)
 * @param cfg config pointer obtained from ai_config_acquire()
 */
void ai_config_release(ai_config_t* cfg);

/**
 * @brief Get the prebuilt csilk_ai_t instance inside the snapshot (must be called while holding cfg)
 * @param cfg valid snapshot pointer obtained from ai_config_acquire()
 * @return csilk_ai_t* driver instance pointer, or NULL
 */
csilk_ai_t* ai_config_get_ai_instance(const ai_config_t* cfg);

/**
 * @brief RAII-style scope guard macro (automatically runs release when leaving the block)
 * @warning This macro expands to a for loop; do not use return, break or goto inside the block to exit early,
 *          as that skips the release clause and leaks the snapshot reference; for early exit, keep a single exit or release explicitly.
 */
#define AI_CONFIG_SCOPE(cfg)                                                                       \
    for (ai_config_t* cfg = ai_config_acquire(), *__once = (void*)1; __once && cfg;                \
         __once = NULL, ai_config_release(cfg))

#ifdef __cplusplus
}
#endif

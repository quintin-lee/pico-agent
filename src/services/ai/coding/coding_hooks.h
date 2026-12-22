#pragma once

#include "services/ai/coding/coding_types.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Replace the active coding lifecycle hooks (thread-safe).
 */
void coding_hooks_set(const ai_coding_hooks_t* hooks);

/**
 * @brief Copy out the active coding lifecycle hooks.
 */
void coding_hooks_get(ai_coding_hooks_t* out);

/**
 * @brief Clear all registered lifecycle hooks.
 */
void coding_hooks_clear(void);

/**
 * @brief Enable or disable execution of registered hooks globally.
 */
void coding_hooks_set_enabled(bool enabled);

/**
 * @brief Returns true if lifecycle hook execution is currently enabled.
 */
bool coding_hooks_is_enabled(void);

/**
 * @brief Returns total number of configured hooks across all lifecycle events.
 */
size_t coding_hooks_total_count(void);

/**
 * @brief Run all PreToolUse hooks before executing a tool.
 *        If any hook exits with code 2, execution is blocked and out_block_reason is filled.
 * @return true to allow tool execution, false if blocked by a hook.
 */
bool coding_hooks_run_pre_tool(const char* workspace_root,
                               const char* tool_name,
                               const char* args_json,
                               char*       out_block_reason,
                               size_t      reason_cap);

/**
 * @brief Run all PostToolUse hooks after a tool finishes (observational, non-blocking).
 */
void coding_hooks_run_post_tool(const char* workspace_root,
                                const char* tool_name,
                                const char* args_json,
                                const char* result_json,
                                bool        is_error,
                                long        duration_ms);

/**
 * @brief Run all Stop hooks when an agent turn completes (observational, non-blocking).
 */
void coding_hooks_run_stop(const char* workspace_root,
                           const char* session_id,
                           const char* status,
                           int         total_tokens,
                           const char* last_message);

/**
 * @brief Run all PreCompact hooks before context compaction.
 *        If any hook exits with code 2, compaction is blocked and out_block_reason is filled.
 * @return true to allow compaction, false if blocked by a hook.
 */
bool coding_hooks_run_pre_compact(const char* workspace_root,
                                  const char* session_id,
                                  const char* trigger,
                                  size_t      message_count,
                                  size_t      estimated_tokens,
                                  const char* focus,
                                  char*       out_block_reason,
                                  size_t      reason_cap);

/**
 * @brief Run all PostCompact hooks after context compaction completes (observational, non-blocking).
 */
void coding_hooks_run_post_compact(const char* workspace_root,
                                   const char* session_id,
                                   const char* trigger,
                                   const char* strategy,
                                   size_t      messages_compacted,
                                   size_t      tokens_before,
                                   size_t      tokens_after,
                                   const char* summary_preview);

#ifdef __cplusplus
}
#endif

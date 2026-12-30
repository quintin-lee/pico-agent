#pragma once

#include "services/ai/coding/context/coding_types.h"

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
 * @brief Replace active hooks with config hooks plus only trusted plugin-shipped hooks.
 */
void coding_hooks_set_with_plugins(const ai_coding_hooks_t* hooks);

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
 * @brief Match a pipe-delimited fnmatch pattern (e.g. "shell_exec|apply_patch" or "mcp__*")
 *        against a tool name. Empty matcher or "*" matches everything.
 */
bool coding_hooks_matcher_matches(const char* matcher, const char* target);

/**
 * @brief Run PreToolUse hooks with matcher filtering, structured JSON stdout
 *        decision/reason support, and optional updatedInput JSON rewriting.
 *        If out_updated_args_json is non-NULL and a hook returns {"updatedInput":{...}},
 *        *out_updated_args_json receives a heap-allocated JSON string (caller frees).
 */
bool coding_hooks_run_pre_tool_ex_cancel(const char*          workspace_root,
                                         const char*          tool_name,
                                         const char*          args_json,
                                         const volatile bool* cancel_token,
                                         char**               out_updated_args_json,
                                         char*                out_block_reason,
                                         size_t               reason_cap);

bool coding_hooks_run_pre_tool_ex(const char* workspace_root,
                                  const char* tool_name,
                                  const char* args_json,
                                  char**      out_updated_args_json,
                                  char*       out_block_reason,
                                  size_t      reason_cap);

bool coding_hooks_run_pre_tool_cancel(const char*          workspace_root,
                                      const char*          tool_name,
                                      const char*          args_json,
                                      const volatile bool* cancel_token,
                                      char*                out_block_reason,
                                      size_t               reason_cap);

/**
 * @brief Run all PreToolUse hooks before executing a tool.
 *        If any hook exits with code 2 (or returns JSON block/deny), execution is blocked.
 * @return true to allow tool execution, false if blocked by a hook.
 */
bool coding_hooks_run_pre_tool(const char* workspace_root,
                               const char* tool_name,
                               const char* args_json,
                               char*       out_block_reason,
                               size_t      reason_cap);

/**
 * @brief Run SessionStart hooks (observational + optional additionalContext injection).
 *        If out_additional_context is non-NULL and hooks emit context, returns a heap string.
 */
void coding_hooks_run_session_start(const char* workspace_root,
                                    const char* session_id,
                                    const char* source,
                                    char**      out_additional_context);

/**
 * @brief Run UserPromptSubmit hooks before executing a user turn.
 *        Exit code 2 or JSON {"decision":"block"|"deny"} / {"continue":false} blocks the turn.
 *        Optional JSON {"additionalContext":"..."} or {"systemMessage":"..."} is returned in *out_additional_context.
 * @return true to allow turn, false if blocked.
 */
bool coding_hooks_run_user_prompt_submit(const char* workspace_root,
                                         const char* session_id,
                                         const char* prompt,
                                         char**      out_additional_context,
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

typedef enum {
    CODING_HOOK_PERM_UNDECIDED = 0,
    CODING_HOOK_PERM_ALLOW = 1,
    CODING_HOOK_PERM_DENY = 2,
} coding_hook_perm_decision_t;

typedef enum {
    CODING_HOOK_ELICIT_UNDECIDED = 0,
    CODING_HOOK_ELICIT_ACCEPT = 1,
    CODING_HOOK_ELICIT_DECLINE = 2,
    CODING_HOOK_ELICIT_CANCEL = 3,
} coding_hook_elicit_action_t;

/**
 * @brief Run SessionEnd hooks on session shutdown/reset/switch (observational).
 */
void coding_hooks_run_session_end(const char* workspace_root,
                                  const char* session_id,
                                  const char* reason);

/**
 * @brief Run SubagentStart hooks (matcher on role). Exit 2 or JSON block/deny blocks launch.
 *        Optional additionalContext/systemMessage is returned via out_additional_context.
 */
bool coding_hooks_run_subagent_start(const char* workspace_root,
                                     const char* agent_id,
                                     const char* role,
                                     const char* prompt,
                                     char**      out_additional_context,
                                     char*       out_block_reason,
                                     size_t      reason_cap);

/**
 * @brief Run SubagentStop hooks when a subagent completes/fails/cancels (observational).
 */
void coding_hooks_run_subagent_stop(const char* workspace_root,
                                    const char* agent_id,
                                    const char* role,
                                    const char* status,
                                    int         turns_completed,
                                    int         total_tokens,
                                    const char* summary);

/**
 * @brief Run PermissionRequest hooks before prompting the user for approval (matcher on tool_name).
 *        Returns ALLOW/DENY if decided by a hook, or UNDECIDED to fall back to UI prompt.
 *        NOTE: Callers MUST enforce AI_EXEC_RULE_FORBID unconditionally before this hook.
 */
coding_hook_perm_decision_t coding_hooks_run_permission_request(const char* workspace_root,
                                                                const char* tool_name,
                                                                const char* target,
                                                                const char* args_json,
                                                                char*       out_reason,
                                                                size_t      reason_cap);

/**
 * @brief Run Notification hooks on turn done, approval wait, input wait, subagent events.
 */
void coding_hooks_run_notification(const char* workspace_root,
                                   const char* session_id,
                                   const char* notif_type,
                                   const char* title,
                                   const char* message);

/**
 * @brief Run Elicitation hooks before presenting an MCP elicitation or request_user_input prompt.
 *        If ACCEPT is returned and the hook supplied content, *out_content_json holds a heap JSON string.
 */
coding_hook_elicit_action_t coding_hooks_run_elicitation(const char* workspace_root,
                                                         const char* server_name,
                                                         const char* message,
                                                         const char* schema_json,
                                                         char**      out_content_json);

#ifdef __cplusplus
}
#endif

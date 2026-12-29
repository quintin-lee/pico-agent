#pragma once

#include "csilk/csilk.h"
#include "csilk/drivers/ai.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CODING_EXEC_POLICY_NO_BUILD  (1u << 0)
#define CODING_EXEC_POLICY_NO_TEST   (1u << 1)
#define CODING_EXEC_POLICY_NO_SCRIPT (1u << 2)
#define CODING_EXEC_POLICY_NO_SHELL  (1u << 3)
#define CODING_EXEC_POLICY_ALL       (CODING_EXEC_POLICY_NO_BUILD | CODING_EXEC_POLICY_NO_TEST | \
                                      CODING_EXEC_POLICY_NO_SCRIPT | CODING_EXEC_POLICY_NO_SHELL)

/**
 * @brief Parse natural-language per-turn execution restrictions from a single
 *        real user message (e.g. "don't run tests", "不要编译").
 *        Quoted examples are ignored.
 */
unsigned coding_exec_policy_from_text(const char* text);

/**
 * @brief Derive the active policy from the latest real user message in a
 *        JSON message array (role/content/synthetic). Synthetic notices and
 *        empty messages are skipped, preserving the previous instruction.
 */
unsigned coding_exec_policy_from_messages_json(const csilk_json_t* messages);

/**
 * @brief Same as above for hydrated runtime AI messages.
 */
unsigned coding_exec_policy_from_ai_messages(const csilk_ai_message_t* msgs, size_t count);

/**
 * @brief Return true when executing `command` would violate `policy`.
 *        Restrictive policies fail closed on ambiguous shell syntax.
 */
bool coding_exec_policy_command_blocked(unsigned policy, const char* command);

/**
 * @brief Apply the policy to a tool call (shell family and run_checks).
 *        Writes a human-readable reason when blocked.
 */
bool coding_exec_policy_tool_blocked(unsigned             policy,
                                     const char*          tool_name,
                                     const csilk_json_t*  args,
                                     char*                reason,
                                     size_t               reason_cap);

/**
 * @brief Build the JSON tool-result payload for a blocked tool call.
 *        Caller owns the returned string.
 */
char* coding_exec_policy_blocked_json(const char* reason);

#ifdef __cplusplus
}
#endif

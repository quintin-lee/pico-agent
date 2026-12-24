#pragma once

#include "services/ai/coding/sandbox/coding_sandbox.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Shared helpers extracted from coding_sandbox.c into
 * coding_sandbox_exec_policy.c. Declared here so coding_sandbox.c's
 * coding_shell_eval_exec_policy() tail section can call them without
 * duplicating definitions.
 */
void coding_sandbox_exec_normalize_leading_binary(const char* seg, char* out, size_t cap);
bool coding_sandbox_exec_extract_next_shell_token(const char** pp, char* out, size_t cap);
bool coding_sandbox_exec_is_dangerous_command(const char* command);
bool coding_sandbox_exec_is_safe_readonly_command(const char* command);

/*
 * A shell_exec call is parallel-batch eligible only when the command is classified
 * safe read-only by the exec-policy authority (no chaining/redirection/mutation).
 * This keeps the parallel-dispatch gate consistent with the approval gate: any command
 * that would require approval, mutate state, or chain shell operators stays serial.
 */
bool coding_exec_policy_shell_parallel_eligible(const csilk_json_t* args);

bool coding_sandbox_exec_command_has_shell_chaining(const char* command);

#ifdef __cplusplus
}
#endif

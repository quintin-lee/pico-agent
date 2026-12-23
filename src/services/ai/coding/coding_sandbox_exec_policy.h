#pragma once

#include "services/ai/coding/coding_sandbox.h"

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

bool coding_sandbox_exec_command_has_shell_chaining(const char* command);
bool coding_sandbox_exec_extract_command_prefix(const char* command, char* out, size_t cap);

#ifdef __cplusplus
}
#endif

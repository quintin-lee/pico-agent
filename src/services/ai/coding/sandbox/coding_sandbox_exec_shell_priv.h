#pragma once

/* Private helpers shared between the shell-wrapper unwrapper units
 * (coding_sandbox_exec_shell*.c) and the exec-policy rule engine
 * (coding_sandbox_exec_policy.c / coding_sandbox_exec_scan.c). Internal
 * symbols only; not part of the public sandbox API. */

#include "services/ai/coding/context/coding_types.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <stdbool.h>
#include <stddef.h>

/* Re-split a GNU `env -S` payload like a shell would and normalize it into
 * `out` (collapses whitespace runs, strips surrounding quotes). Returns false
 * for empty payloads or when the result would not fit `cap`. Defined in
 * coding_sandbox_exec_shell_env.c. */
bool th_env_s_payload_to_command(const char* payload, char* out, size_t cap);

/* Match the exec rules against every command/backtick substitution inside
 * `cmd` (coding_sandbox_exec_scan.c). Called with the rules lock held by
 * coding_exec_policy_match_rule_ex; recursion is bounded by SCAN_MAX_DEPTH.
 * `match_segments_depth_locked` is the policy engine's segment matcher, also
 * invoked lock-held by its caller. */
ai_exec_rule_action_t match_segments_depth_locked(const char* cmd,
                                                  char*       out_just,
                                                  size_t      just_cap,
                                                  int         depth,
                                                  bool        allow_all_allow);

ai_exec_rule_action_t th_exec_scan_cmd_substitutions(const char* cmd,
                                                     char*       out_just,
                                                     size_t      just_cap,
                                                     int         depth);
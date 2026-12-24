#ifndef PICO_AGENT_CODING_SANDBOX_EXEC_POLICY_PRIV_H
#define PICO_AGENT_CODING_SANDBOX_EXEC_POLICY_PRIV_H

#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/sandbox/coding_sandbox_exec_policy.h"

#include <stdbool.h>
#include <stddef.h>

/* Exported by coding_sandbox_exec_shell.c */
const char* coding_exec_policy_skip_leading_env_assignments(const char* seg);
bool        coding_exec_policy_unwrap_shell_wrapper(const char* seg,
                                                    char*       out,
                                                    size_t      cap,
                                                    bool*       out_was_shell_c);

#endif /* PICO_AGENT_CODING_SANDBOX_EXEC_POLICY_PRIV_H */

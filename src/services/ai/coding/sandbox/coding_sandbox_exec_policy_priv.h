#ifndef PICO_AGENT_CODING_SANDBOX_EXEC_POLICY_PRIV_H
#define PICO_AGENT_CODING_SANDBOX_EXEC_POLICY_PRIV_H

#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/sandbox/coding_sandbox_exec_policy.h"

#include <stdbool.h>
#include <stddef.h>

/* Exported by coding_sandbox_exec_shell.c */
bool        coding_sandbox_exec_has_unquoted_single_amp(const char* command);
void        coding_sandbox_exec_normalize_segment_tokens(const char* seg, char* out, size_t cap);
const char* coding_exec_policy_skip_leading_env_assignments(const char* seg);
bool        coding_exec_policy_unwrap_shell_wrapper(const char* seg,
                                                    char*       out,
                                                    size_t      cap,
                                                    bool*       out_was_shell_c);

/* Exported by coding_sandbox_exec_rules.c */
void                  coding_exec_rules_skip_ws_and_comments(const char** pp);
bool                  coding_exec_rules_parse_quoted_string(const char** pp,
                                                            char*        out,
                                                            size_t       cap);
void                  coding_exec_rules_skip_balanced_brackets(const char** pp);
size_t                coding_exec_rules_parse_pattern_combos(const char** pp,
                                                             char         combos[][128],
                                                             size_t       max_combos);
ai_exec_rule_action_t coding_exec_rules_parse_decision(const char** pp);
char*                 coding_exec_rules_read_file_text(const char* path,
                                                       bool        allow_empty,
                                                       char*       err_buf,
                                                       size_t      err_cap);

#endif /* PICO_AGENT_CODING_SANDBOX_EXEC_POLICY_PRIV_H */

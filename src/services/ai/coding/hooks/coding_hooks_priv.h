#ifndef PICO_AGENT_CODING_HOOKS_PRIV_H
#define PICO_AGENT_CODING_HOOKS_PRIV_H

#include "services/ai/coding/hooks/coding_hooks.h"

#include <stdbool.h>
#include <stddef.h>

#define CODING_HOOK_MAX_OUTPUT_BYTES 4096

/* Exported by coding_hooks.c */
bool coding_hooks_snapshot_if_enabled(ai_coding_hooks_t* out_snap);
int  coding_hooks_exec_cmd_cancel(const char*          workspace_root,
                                  const char*          cmd,
                                  const char*          stdin_json,
                                  const volatile bool* cancel_token,
                                  char*                out_stdout,
                                  size_t               stdout_cap,
                                  char*                out_stderr,
                                  size_t               stderr_cap);
int  coding_hooks_exec_cmd(const char* workspace_root,
                           const char* cmd,
                           const char* stdin_json,
                           char*       out_stdout,
                           size_t      stdout_cap,
                           char*       out_stderr,
                           size_t      stderr_cap);
int  coding_hooks_exec_cmd_simple(const char* workspace_root,
                                  const char* cmd,
                                  const char* stdin_json,
                                  char*       out_msg,
                                  size_t      msg_cap);
bool coding_hooks_append_context_line(char** dst, const char* addition);
bool coding_hooks_parse_json_stdout(const char* stdout_text,
                                    bool*       out_blocked,
                                    char*       reason_buf,
                                    size_t      reason_cap,
                                    char**      out_updated_input_json,
                                    char**      out_extra_context);

#endif /* PICO_AGENT_CODING_HOOKS_PRIV_H */

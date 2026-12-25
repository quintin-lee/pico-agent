#pragma once

#include "cli/exec/coding_cli_priv.h"
#include "services/ai/policy/permission.h"
#include "services/ai/runtime/loop.h"

#include <stdbool.h>

int coding_cli_exec_run_priv_parse_resume_opts(int argc, char** argv, cli_opts_t* opts);

int coding_cli_exec_run_priv_load_output_schema(const char*    schema_path,
                                                const char*    prompt,
                                                csilk_json_t** out_schema,
                                                char**         out_wrapped_prompt);

int coding_cli_exec_run_priv_prepare_hooks_prompt(const char* ws_real,
                                                  const char* session_id,
                                                  bool        is_exec_resume,
                                                  const char* prompt,
                                                  char**      out_effective_prompt);

bool coding_cli_exec_run_priv_is_git_repo(const char* ws_real);

int coding_cli_exec_run_priv_repair_output_schema(const char*                  ws_real,
                                                  const cli_opts_t*            opts,
                                                  ai_approval_session_cache_t* cache,
                                                  csilk_json_t**               history_ptr,
                                                  const csilk_json_t*          parsed_output_schema,
                                                  ai_runtime_stats_t*          stats,
                                                  char**                       last_msg_ptr);

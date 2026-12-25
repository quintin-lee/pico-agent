#pragma once

#include "cli/exec/coding_cli_priv.h"
#include "services/ai/policy/permission.h"

#include <limits.h>
#include <stdbool.h>

typedef enum {
    CODING_CLI_REPL_CMD_PROMPT = 0,
    CODING_CLI_REPL_CMD_HANDLED,
    CODING_CLI_REPL_CMD_RETRY,
    CODING_CLI_REPL_CMD_EXIT
} coding_cli_repl_cmd_result_t;

typedef struct {
    cli_opts_t*                 opts;
    pico_coding_config_t*       cfg;
    char                        ws_real[PATH_MAX];
    char                        session_id[64];
    char                        cur_model[128];
    char                        cur_provider[64];
    char                        cur_effort[16];
    ai_sandbox_mode_t           cur_sandbox;
    ai_approval_policy_t        cur_approval;
    bool                        cur_thinking;
    int                         total_tokens;
    int                         last_prompt_tokens;
    int                         total_tool_calls;
    double                      total_cost;
    ai_approval_session_cache_t cache;
    pico_undo_stack_t           undo_stack;
    csilk_json_t*               history;
    char*                       last_failed_prompt;
} coding_cli_repl_priv_state_t;

coding_cli_repl_cmd_result_t coding_cli_repl_priv_handle_cmd(
    coding_cli_repl_priv_state_t* st, const char* line);

void coding_cli_repl_priv_run_turn(
    coding_cli_repl_priv_state_t* st, const char* prompt_to_run, bool is_retry_cmd);

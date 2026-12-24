#pragma once

#include "cli/exec/coding_cli.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/model/vision.h"
#include "services/ai/runtime/loop.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern volatile bool g_cli_cancel;
extern bool          g_cli_codex_events;
extern bool          g_cli_verbose;
extern char          g_cli_thread_id[64];

typedef struct {
    const char*          cwd;
    ai_sandbox_mode_t    sandbox;
    bool                 has_sandbox;
    ai_approval_policy_t approval;
    bool                 has_approval;
    const char*          model;
    const char*          provider;
    const char*          reasoning_effort;
    const char*          config_path;
    const char*          profile;
    const char*          config_overrides[32];
    size_t               config_override_count;
    const char*          extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t               extra_writable_dir_count;
    const char*          resume_id;
    bool                 continue_latest;
    bool                 open_resume_picker;
    bool                 fork_session;
    bool                 ephemeral;
    int                  max_turns;
    bool                 has_max_turns;
    bool                 json_output;
    bool                 codex_events;
    bool                 enable_thinking;
    bool                 has_thinking;
    bool                 enable_web_search;
    bool                 has_web_search;
    const char*          image_paths[AI_VISION_MAX_IMAGES];
    size_t               image_count;
    const char*          color_mode;
    bool                 skip_git_repo_check;
    bool                 plain;
    bool                 no_alt_screen;
    bool                 approve_for_me;
    bool                 fast_mode;
    bool                 strict_config;
    bool                 ignore_user_config;
    bool                 ignore_rules;
    const char*          remote_url;
    const char*          remote_auth_token_env;
    bool                 verbose;
    bool                 help;
    const char*          output_last_message;
    const char*          output_schema_path;
    bool                 use_worktree;
    const char*          worktree_name;
    const char*          worktree_base;
    const char*          prompt;
} cli_opts_t;


void coding_cli_sigint_handler(int sig);
bool coding_cli_shell_escape_single_quoted(const char* src, char* out, size_t cap);
void coding_cli_print_exec_usage(void);
void coding_cli_print_cli_usage(void);
int coding_cli_parse_opts(int argc, char** argv, cli_opts_t* opts, bool allow_positional);
int coding_cli_apply_layered_config(const char* ws_real, cli_opts_t* opts, pico_coding_config_t* out_cfg);
char* coding_cli_read_stdin_all(void);
void coding_cli_truncate_history_to(csilk_json_t** history_ptr, size_t keep_len);
void coding_cli_pop_trailing_user_msg(csilk_json_t** history_ptr);
void coding_cli_shell_print_chunk(const char* stream, const char* chunk, void* udata);
void coding_cli_plain_save_session(const char* session_id, const char* workspace_root, const char* provider, const char* model, ai_sandbox_mode_t sandbox, ai_approval_policy_t approval, int total_tokens, double total_cost, const csilk_json_t* history);
char* coding_cli_read_file_text_simple(const char* path);
int coding_cli_write_output_file_atomic(const char* path, const char* content);
bool coding_cli_get_pico_home(char* out, size_t cap);
int coding_cli_ensure_dir(const char* path);
int coding_cli_run_single_turn(const char* workspace_root, const char* const* extra_writable_dirs, size_t extra_writable_dir_count, ai_sandbox_mode_t sandbox, ai_approval_policy_t approval, const char* provider, const char* model, const char* reasoning_effort, int max_turns, bool enable_thinking, bool enable_web_search, const char* const* image_paths, size_t image_count, bool json_output, ai_approval_session_cache_t* approval_cache, pico_undo_stack_t* undo_stack, csilk_json_t** history_ptr, const char* prompt, bool interactive_tty, ai_runtime_stats_t* out_stats, char** out_last_message);

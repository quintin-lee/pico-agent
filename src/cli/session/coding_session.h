#pragma once

#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_types.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------- */
/* Session persistence (SQLite store ~/.pico-agent/sessions.db; legacy JSON   */
/* files are only used as a fallback while the store is unavailable)          */
/* -------------------------------------------------------------------------- */

typedef struct {
    char                 id[64];
    char                 title[128];
    char                 workspace_root[PATH_MAX];
    char                 provider[64];
    char                 model[128];
    char                 reasoning_effort[16];
    char                 git_branch[128];
    char                 git_commit[48];
    char                 forked_from[64];
    char                 worktree_base_repo[PATH_MAX];
    char                 worktree_name[128];
    ai_sandbox_mode_t    sandbox;
    ai_approval_policy_t approval;
    int64_t              created_at;
    int64_t              updated_at;
    int64_t              updated_at_ms;
    int                  message_count;
    int                  total_tokens;
    int                  prompt_tokens;
    int                  completion_tokens;
    int                  cached_tokens;
    int                  reasoning_tokens;
    int                  compact_count;
    int                  last_prompt_tokens;
    double               total_cost;
    char                 last_response_id[128];
} pico_cli_session_meta_t;

void pico_cli_session_generate_id(char* out, size_t cap);
bool pico_cli_session_get_dir(char* out, size_t cap);
bool pico_cli_session_is_safe_id(const char* id);
int  pico_cli_session_save(const pico_cli_session_meta_t* meta, const csilk_json_t* history);
int  pico_cli_session_load(const char*              id_or_prefix,
                           pico_cli_session_meta_t* out_meta,
                           csilk_json_t**           out_history);
int  pico_cli_session_fork(const char*              src_id_or_prefix,
                           pico_cli_session_meta_t* out_meta,
                           csilk_json_t**           out_history);
int  pico_cli_session_delete(const char* id_or_prefix);
int  pico_cli_session_rename(const char* id_or_prefix, const char* new_title);
int  pico_cli_compact_history(csilk_json_t** history_ptr,
                              const char*    focus,
                              const char*    provider,
                              const char*    model,
                              bool           use_llm,
                              bool*          out_used_llm);
int  pico_cli_session_find_latest(const char* workspace_root, char* out_id, size_t cap);
int  pico_cli_session_list(const char*              workspace_root_filter,
                           pico_cli_session_meta_t* out_items,
                           size_t                   max_items);
int  pico_cli_rollout_append(const char*         session_id,
                             const char*         event_type,
                             const csilk_json_t* payload);

/* -------------------------------------------------------------------------- */
/* Per-turn file snapshot undo stack (/undo)                                  */
/* -------------------------------------------------------------------------- */

#define PICO_UNDO_MAX_TURNS 24

typedef struct {
    char*  abs_path;
    char*  rel_path;
    bool   existed;
    char*  content;
    size_t content_len;
    mode_t mode;
} pico_undo_file_t;

typedef struct {
    pico_undo_file_t* files;
    size_t            count;
    size_t            cap;
    size_t            history_len_before;
    char              label[96];
    bool              is_git_snapshot;
    bool              had_mutation;
    char              ghost_tree[64];
    char              workspace_root[PATH_MAX];
} pico_undo_turn_t;

typedef struct {
    pico_undo_turn_t turns[PICO_UNDO_MAX_TURNS];
    size_t           turn_count;
    bool             in_turn;
    pico_undo_turn_t pending;
} pico_undo_stack_t;

void pico_undo_stack_init(pico_undo_stack_t* st);
void pico_undo_stack_free(pico_undo_stack_t* st);
void pico_undo_stack_clear(pico_undo_stack_t* st);
void pico_undo_begin_turn(pico_undo_stack_t* st, size_t history_len_before);
void pico_undo_begin_turn_labeled(pico_undo_stack_t* st,
                                  size_t             history_len_before,
                                  const char*        label);
void pico_undo_begin_turn_git(pico_undo_stack_t* st,
                              size_t             history_len_before,
                              const char*        label,
                              const char*        workspace_root);
void pico_undo_mark_mutation(pico_undo_stack_t* st);
void pico_undo_snapshot_file_ex(pico_undo_stack_t* st,
                                const char*        workspace_root,
                                const char* const* extra_writable_dirs,
                                size_t             extra_writable_dir_count,
                                const char*        rel_path);
void pico_undo_snapshot_file(pico_undo_stack_t* st,
                             const char*        workspace_root,
                             const char*        rel_path);
void pico_undo_snapshot_apply_patch_args(pico_undo_stack_t* st,
                                         const char*        workspace_root,
                                         const char*        args_json);
void pico_undo_commit_turn(pico_undo_stack_t* st);
void pico_undo_discard_turn(pico_undo_stack_t* st);
int  pico_undo_pop_and_restore(pico_undo_stack_t* st,
                               char*              summary_buf,
                               size_t             summary_cap,
                               size_t*            out_history_len_before);
int  pico_undo_rewind_to(pico_undo_stack_t* st,
                         size_t             target_count,
                         char*              summary_buf,
                         size_t             summary_cap,
                         size_t*            out_history_len_before);
void pico_undo_format_touched_files(const pico_undo_stack_t* st, char* out, size_t cap);
csilk_json_t* pico_undo_checkpoints_to_json(const pico_undo_stack_t* st);
int  pico_undo_checkpoints_from_json(pico_undo_stack_t* st, const csilk_json_t* arr);

/* -------------------------------------------------------------------------- */
/* @file mentions & workspace file discovery                                  */
/* -------------------------------------------------------------------------- */

char* pico_cli_expand_at_mentions(const char* workspace_root,
                                  const char* prompt,
                                  char*       out_attached_summary,
                                  size_t      summary_cap);

size_t pico_cli_find_workspace_files(const char* workspace_root,
                                     const char* query,
                                     char**      out_paths,
                                     size_t      max_results);

/* -------------------------------------------------------------------------- */
/* Persistent input history (SQLite cli_input_history table; the legacy       */
/* history.jsonl file is imported once and only used as a fallback while the  */
/* store is unavailable)                                                      */
/* -------------------------------------------------------------------------- */

size_t pico_cli_history_load(char** out_items, size_t max_items);
int    pico_cli_history_append(const char* line);

/* -------------------------------------------------------------------------- */
/* Formatting, git summary, export, clipboard, provider/model helpers         */
/* -------------------------------------------------------------------------- */

void pico_cli_git_summary(const char* workspace_root,
                          char*       branch_out,
                          size_t      branch_cap,
                          int*        dirty_count_out);

void pico_cli_git_head_short(const char* workspace_root,
                             char*       out_sha,
                             size_t      cap);

typedef enum {
    PICO_TOOL_CAT_OTHER = 0,
    PICO_TOOL_CAT_EXPLORE,
    PICO_TOOL_CAT_EDIT,
    PICO_TOOL_CAT_EXEC,
    PICO_TOOL_CAT_CHECK,
    PICO_TOOL_CAT_WEB,
    PICO_TOOL_CAT_AGENT,
    PICO_TOOL_CAT_PLAN,
    PICO_TOOL_CAT_MEMORY,
    PICO_TOOL_CAT_MCP
} pico_tool_category_t;

const char*          pico_cli_tool_display_verb(const char* name, char* buf, size_t cap);
pico_tool_category_t pico_cli_tool_category(const char* name);
void                 pico_cli_format_duration_ms(int64_t ms, char* out, size_t cap);

void pico_cli_format_tool_call(const char* name,
                               const char* args_json,
                               char*       out,
                               size_t      cap);

void pico_cli_format_tool_result(const char* name,
                                 const char* result_json,
                                 char*       out,
                                 size_t      cap,
                                 bool*       out_is_err);

int pico_cli_export_markdown(const char*         out_path,
                             const char*         workspace_root,
                             const char*         model,
                             const csilk_json_t* history);

void pico_cli_osc52_copy(const char* text, size_t len);

size_t pico_cli_estimate_history_tokens(const csilk_json_t* history);

void pico_cli_format_models_list(const char* active_provider,
                                 const char* active_model,
                                 char*       out,
                                 size_t      cap);

bool pico_cli_check_provider_ready(const char* provider_override,
                                   char*       out_provider,
                                   size_t      prov_cap,
                                   char*       out_model,
                                   size_t      model_cap,
                                   char*       out_warn,
                                   size_t      warn_cap);

void pico_cli_fire_notify(const char* notify_cmd,
                          const char* session_id,
                          const char* workspace_root,
                          const char* status,
                          int         total_tokens,
                          const char* last_message,
                          bool        wait_bounded);

#ifdef __cplusplus
}
#endif

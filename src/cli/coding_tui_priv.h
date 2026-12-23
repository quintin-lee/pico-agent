#pragma once

#include "cli/coding_tui.h"
#include "services/ai/coding/coding_types.h"
#include "cli/coding_session.h"
#include "cli/coding_tui_ansi.h"
#include "services/ai/coding/coding_compact.h"
#include "services/ai/coding/coding_prompts.h"
#include "services/ai/coding/coding_skills.h"
#include "services/ai/coding/coding_image.h"
#include "services/ai/coding/coding_hooks.h"
#include "services/ai/model/provider.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/web_search_tool.h"
#include "services/ai/coding/coding_subagent.h"
#include "services/ai/coding/coding_local_mcp.h"
#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/coding/coding_context.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>


/* ── Limits ───────────────────────────────────────────────────────────── */

#define TUI_MAX_INPUT_HIST   128
#define TUI_MAX_ENTRIES      1024
#define TUI_TOOL_OUT_LIMIT   262144
#define TUI_MAX_POPUP_ITEMS  6
#define TUI_MAX_COMPOSER_ROW 6
#define TUI_IN_BUF_CAP       512
#define TUI_ESC_TIMEOUT_MS   30
#define TUI_MAX_SEQ_LEN      48

/* ── Dynamic string buffer ────────────────────────────────────────────── */

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} sbuf_t;

extern void sb_reserve(sbuf_t* b, size_t extra);
extern void sb_append_n(sbuf_t* b, const char* s, size_t n);
extern void sb_append(sbuf_t* b, const char* s);
extern void sb_printf(sbuf_t* b, const char* fmt, ...);
extern void sb_clear(sbuf_t* b);
extern void sb_free(sbuf_t* b);

/* ── UTF-8 / ANSI helpers ─────────────────────────────────────────────── */

extern size_t utf8_next_char(const char* s, size_t len, size_t pos, int* out_width);
extern size_t utf8_prev_char(const char* s, size_t pos);
extern int utf8_display_width(const char* s, size_t len);
extern int sb_append_clipped(sbuf_t* dst, const char* plain, int max_cols);
extern void tui_sanitize_plain(const char* src, size_t len, sbuf_t* out, bool keep_newlines);

/* ── Rendered line list ───────────────────────────────────────────────── */

typedef struct {
    char* text;
} vline_t;

typedef struct {
    vline_t* items;
    size_t   count;
    size_t   cap;
} vlines_t;

extern void vl_push_owned(vlines_t* vl, char* s);
extern void vl_free(vlines_t* vl);

/* ── Transcript data model ────────────────────────────────────────────── */

typedef enum {
    ENTRY_SYSTEM = 0,
    ENTRY_BANNER,
    ENTRY_USER,
    ENTRY_ASSISTANT,
    ENTRY_THINKING,
    ENTRY_TOOL,
    ENTRY_DIFF,
    ENTRY_PLAN,
    ENTRY_COMPACT,
    ENTRY_ERROR
} entry_kind_t;

typedef struct {
    entry_kind_t kind;
    char         title[128];
    char         tool_id[128];
    char         args[512];
    bool         done;
    bool         is_err;
    int64_t      started_ms;
    int64_t      elapsed_ms;
    int          render_line_start;
    sbuf_t       text;
    sbuf_t       output;
} tui_entry_t;

typedef struct {
    const char* cmd;
    const char* desc;
} slash_cmd_t;

extern const slash_cmd_t k_slash_cmds[];
extern size_t            k_slash_cmd_count;

extern int64_t tui_monotonic_ms(void);

/* ── Application state ────────────────────────────────────────────────── */

typedef enum {
    POPUP_NONE = 0,
    POPUP_SLASH,
    POPUP_AT_FILE,
    POPUP_SKILL,
    POPUP_PROMPT
} popup_kind_t;

typedef enum {
    MODAL_NONE = 0,
    MODAL_MODEL,
    MODAL_RESUME,
    MODAL_APPROVALS,
    MODAL_EFFORT,
    MODAL_HIST_SEARCH,
    MODAL_SKILLS,
    MODAL_MCP,
    MODAL_PROMPTS,
    MODAL_REWIND,
    MODAL_PERSONALITY,
    MODAL_FEATURES,
    MODAL_THEME,
    MODAL_STATUSLINE,
    MODAL_FIND
} tui_modal_kind_t;

typedef struct {
    char id[64];
    char header[64];
    char question[320];
    char opt_labels[6][96];
    char opt_descs[6][160];
    int  opt_count;
} tui_ui_question_t;

typedef struct {
    char label[160];
    char desc[200];
    char value[256];
    char extra[64];
    bool active;
} tui_modal_item_t;

typedef struct {
    pthread_mutex_t state_lock;
    pthread_cond_t  approval_cond;
    pthread_cond_t  user_input_cond;
    bool              user_input_pending;
    bool              user_input_resolved;
    bool              user_input_cancelled;

    int          wake_pipe[2];
    int          rows;
    int          cols;
    atomic_bool  dirty;
    atomic_bool  quit_requested;
    int          scroll_offset;
    int          scroll_target_entry;
    char         find_status[256];
    int          last_max_scroll;
    int          last_total_lines;
    bool         show_thinking;
    bool         expand_outputs;
    bool         ctrl_c_warned;
    bool         popup_dismissed;
    bool         last_sessions_all;

    char                 session_id[64];
    char                 session_title[128];
    char                 workspace_root[PATH_MAX];
    char                 git_branch[128];
    int                  git_dirty_count;
    char                 provider[64];
    char                 model[128];
    char                 reasoning_effort[16];
    char                 personality[24];
    ai_sandbox_mode_t    sandbox;
    bool                 restore_sandbox_after_turn;
    ai_sandbox_mode_t    saved_sandbox_before_turn;
    ai_approval_policy_t approval;
    int                  max_turns;
    int                  context_window;
    bool                 enable_thinking;
    bool                 ephemeral;
    bool                 bwrap_ok;
    bool                 landlock_ok;
    int                  landlock_abi;
    char*                session_start_hook_ctx;
    char                 extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t               extra_writable_dir_count;

    ai_approval_session_cache_t approval_cache;
    pico_undo_stack_t           undo_stack;
    csilk_json_t*               history;

    bool          turn_running;
    bool          shell_mode;
    bool          compact_mode;
    char          compact_focus[512];
    char          active_plan_json[4096];
    bool          turn_had_patch_success;
    bool          last_turn_was_cancelled;
    bool          last_turn_failed;
    sbuf_t        last_failed_prompt;
    sbuf_t        last_failed_display_prompt;
    char          last_failed_images[AI_VISION_MAX_IMAGES][PATH_MAX];
    size_t        last_failed_image_count;
    size_t        last_failed_history_len;
    pthread_t     turn_thread;
    bool          turn_thread_valid;
    volatile bool turn_cancel;
    time_t        turn_start_sec;
    int64_t       turn_started_ms;
    bool          enable_web_search;
    bool          plan_mode;
    bool          enable_subagents;
    char          subagent_auto_mode[16];
    int           auto_compact_pct;
    bool          enable_bell;
    bool          mouse_scroll_enabled;
    bool          history_disabled;
    char          notify_cmd[512];
    char          pending_images[AI_VISION_MAX_IMAGES][PATH_MAX];
    size_t        pending_image_count;
    int           spinner_idx;
    char          active_status_text[160];
    char          active_plan_summary[160];
    sbuf_t        active_prompt;
    sbuf_t        active_display_prompt;
    sbuf_t        active_shell_cmd;
    sbuf_t        queued_prompt;
    sbuf_t        steer_prompt;
    char          theme[16];
    bool          status_show_git;
    bool          status_show_tokens;
    bool          status_show_effort;
    size_t        active_shell_entry_idx;
    sbuf_t        active_asst_acc;
    size_t        active_asst_idx;
    bool          has_active_asst;
    size_t        active_think_idx;
    bool          has_active_think;

    int     last_iterations;
    int     last_tool_calls;
    int     last_tokens;
    int64_t last_elapsed_ms;
    int     session_prompt_tokens;
    int     last_prompt_tokens;
    int     compact_count;
    int     session_completion_tokens;
    int     session_total_tokens;
    int     session_tool_calls;
    double  session_cost;
    int     turn_count;

    bool                   approval_pending;
    bool                   approval_resolved;
    ai_approval_request_t  approval_req;
    ai_approval_decision_t approval_decision;
    char                   approval_feedback[512];
    int                    approval_btn_idx;
    bool                   approval_feedback_mode;
    sbuf_t                 feedback_input;

    tui_ui_question_t ui_questions[3];
    int               ui_q_count;
    int               ui_q_idx;
    int               ui_opt_sel;
    bool              ui_custom_mode;
    sbuf_t            ui_custom_input;
    char              ui_answers[3][512];

    tui_entry_t* entries;
    size_t       entry_count;
    size_t       entry_cap;

    sbuf_t          input;
    size_t          cursor;
    bool            in_paste;
    bool            paste_prev_cr;
    sbuf_t          paste_buf;
    char*           pasted_chunks[8];
    size_t          pasted_count;
    char            in_buf[TUI_IN_BUF_CAP];
    size_t          in_len;
    bool            esc_pending;
    struct timespec esc_since;
    int64_t         last_idle_esc_ms;
    char*           input_hist[TUI_MAX_INPUT_HIST];
    int             hist_count;
    int             hist_pos;
    sbuf_t          hist_draft;

    int   popup_sel;
    char  at_cache_query[256];
    char  at_cache_ws[PATH_MAX];
    bool  at_cache_valid;
    char* at_cache_items[TUI_MAX_POPUP_ITEMS];
    int   at_cache_count;
    char  skill_cache_names[TUI_MAX_POPUP_ITEMS][128];
    char  skill_cache_descs[TUI_MAX_POPUP_ITEMS][160];
    int   skill_cache_count;

    tui_modal_kind_t  modal_kind;
    char              modal_title[96];
    bool              modal_filterable;
    sbuf_t            modal_filter;
    int               modal_sel;
    int               modal_scroll;
    tui_modal_item_t* modal_items;
    size_t            modal_count;
    size_t            modal_cap;
} tui_app_t;

extern void tui_app_init(tui_app_t* app);
extern void tui_app_free(tui_app_t* app);
extern void tui_wake(tui_app_t* app);
extern size_t tui_add_entry_locked(tui_app_t* app, entry_kind_t kind, const char* title, const char* text);
extern void tui_add_system_msg(tui_app_t* app, const char* text);
extern void tui_add_error_msg(tui_app_t* app, const char* text);
extern void tui_refresh_git_summary(tui_app_t* app);
extern void tui_save_session_locked(tui_app_t* app);
extern void tui_add_compact_entry_locked(tui_app_t* app, const char* trigger, const char* strategy, size_t msgs_compacted, size_t tok_before, size_t tok_after, const char* summary);
extern void tui_rebuild_transcript_from_history_locked(tui_app_t* app);
extern void tui_clear_at_cache(tui_app_t* app);
extern bool tui_detect_at_token(const tui_app_t* app, size_t* out_start, size_t* out_end, char* out_query, size_t qcap);
extern bool tui_detect_dollar_token(const tui_app_t* app, size_t* out_start, size_t* out_end, char* out_query, size_t qcap);
extern popup_kind_t tui_update_popup(tui_app_t* app, int* out_indices, int* out_count);
extern void tui_cycle_mode(tui_app_t* app);
extern void tui_pop_trailing_user_locked(tui_app_t* app);
extern void tui_clear_pasted_chunks(tui_app_t* app);
extern char* tui_expand_paste_pills(tui_app_t* app, const char* raw);
extern bool tui_is_exploration_tool_entry(const tui_entry_t* e);

/* ── Terminal restore state ───────────────────────────────────────────── */

extern struct termios        g_orig_termios;
extern volatile sig_atomic_t g_term_raw_active;
extern volatile sig_atomic_t g_resize_flag;
extern volatile sig_atomic_t g_cont_flag;
extern volatile sig_atomic_t g_fatal_sig;
extern int                   g_wake_write_fd;
extern int                   g_orig_stderr_fd;

extern void tui_wake_from_signal(void);
extern void tui_restore_terminal(void);
extern void tui_sigwinch_handler(int sig);
extern void tui_sigcont_handler(int sig);
extern void tui_fatal_sig_handler(int sig);

/* ── Runtime callbacks ────────────────────────────────────────────────── */

extern void tui_on_text_chunk(const char* chunk, void* udata);
extern void tui_on_thinking_chunk(const char* chunk, void* udata);
extern void tui_on_tool_call(const char* id, const char* name, const char* args_json, void* udata);
extern void tui_on_tool_result(const char* id, const char* name, const char* result_json, void* udata);
extern void tui_on_tool_output_chunk(const char* call_id, const char* stream, const char* chunk, void* udata);
extern void tui_on_file_diff(const char* call_id, const char* path, const char* diff_text, void* udata);
extern void tui_on_plan_update(const char* call_id, const char* plan_json, void* udata);
extern int tui_on_approval_request(const ai_approval_request_t* req, ai_approval_decision_t* out_decision, char* out_feedback, size_t feedback_cap, void* udata);
extern int tui_on_user_input_request(const char* call_id, const char* questions_json, char* out_answers_json, size_t answers_cap, void* udata);
extern bool tui_on_steer_poll(char* out_msg, size_t cap, void* udata);
extern void tui_on_compact(const char* trigger, const char* strategy, size_t messages_compacted, size_t tokens_before, size_t tokens_after, const char* summary, void* udata);
extern void tui_on_error(const ai_runtime_status_t* status, void* udata);
extern void tui_on_retry(int attempt, int max_retries, int delay_ms, const char* reason, void* udata);
extern void tui_on_done(const ai_runtime_stats_t* stats, void* udata);

/* ── Workers ──────────────────────────────────────────────────────────── */

extern void* tui_turn_worker(void* arg);
extern void* tui_shell_worker(void* arg);

/* ── Slash commands ───────────────────────────────────────────────────── */

extern void tui_handle_slash(tui_app_t* app, const char* line);

/* ── Rendering ────────────────────────────────────────────────────────── */

extern void tui_render(tui_app_t* app);
extern void tui_render_header(tui_app_t* app);
extern void tui_render_footer(tui_app_t* app);
extern void tui_render_transcript(tui_app_t* app);
extern void tui_render_input(tui_app_t* app);
extern void tui_render_popups(tui_app_t* app);
extern void tui_render_modals(tui_app_t* app);

/* ── Input editing ────────────────────────────────────────────────────── */

extern void tui_input_init(tui_app_t* app);
extern void tui_input_free(tui_app_t* app);
extern void tui_input_handle_key(tui_app_t* app, int ch);
extern void tui_input_process_bytes(tui_app_t* app);
extern void tui_input_insert_text(tui_app_t* app, const char* text, size_t len);
extern void tui_input_backspace(tui_app_t* app);
extern void tui_input_delete(tui_app_t* app);
extern void tui_input_move_left(tui_app_t* app);
extern void tui_input_move_right(tui_app_t* app);
extern void tui_input_home(tui_app_t* app);
extern void tui_input_end(tui_app_t* app);
extern void tui_input_history_up(tui_app_t* app);
extern void tui_input_history_down(tui_app_t* app);
extern void tui_input_complete(tui_app_t* app);
extern void tui_input_submit(tui_app_t* app);
extern void tui_input_clear(tui_app_t* app);
extern bool tui_input_escape_pending(const tui_app_t* app);

/* ── Entry point ──────────────────────────────────────────────────────── */

int pico_tui_run(const pico_tui_options_t* opts);

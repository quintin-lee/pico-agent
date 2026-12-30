#pragma once

#include "cli/tui/coding_tui.h"
#include "services/ai/coding/context/coding_types.h"
#include "cli/session/coding_session.h"
#include "cli/tui/coding_tui_ansi.h"
#include "cli/tui/coding_tui_theme.h"
#include "cli/tui/coding_tui_mermaid.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/model/provider.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/web_search_tool.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_context.h"

#include <pthread.h>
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
/* Cap each streamed entry's text/output buffer. Tool outputs already stop at
 * TUI_TOOL_OUT_LIMIT; assistant/thinking streams are unbounded otherwise and a
 * single long answer could grow one sbuf_t past physical memory. 32 MiB per
 * entry keeps a full 1024-entry ring bounded while far beyond any real answer. */
#define TUI_ENTRY_TEXT_LIMIT (32U * 1024U * 1024U)
#define TUI_TOOL_OUT_LIMIT   262144
#define TUI_MAX_POPUP_ITEMS  6
#define TUI_MAX_COMPOSER_ROW 6
#define TUI_IN_BUF_CAP       512
#define TUI_ESC_TIMEOUT_MS   30
#define TUI_MAX_SEQ_LEN      48

/* Pastes of at least this many chars (or >= 3 newlines) collapse into a
 * [Pasted #n] pill; up to TUI_MAX_PASTED_CHUNKS pills are kept per turn. */
#define TUI_PASTE_PILL_MIN_CHARS 240
#define TUI_PASTE_PILL_MIN_LINES 3
#define TUI_MAX_PASTED_CHUNKS    8

/* ── Dynamic string buffer ────────────────────────────────────────────── */

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} sbuf_t;

extern void sb_reserve(sbuf_t* b, size_t extra);
extern void sb_append_n(sbuf_t* b, const char* s, size_t n);
extern void sb_append(sbuf_t* b, const char* s);
/** Append at most `limit - b->len` bytes; silent no-op once the limit is hit. */
extern void sb_append_n_clamped(sbuf_t* b, const char* s, size_t n, size_t limit);
extern void sb_printf(sbuf_t* b, const char* fmt, ...);
extern void sb_clear(sbuf_t* b);
extern void sb_free(sbuf_t* b);

/* ── UTF-8 / ANSI helpers ─────────────────────────────────────────────── */

extern size_t utf8_next_char(const char* s, size_t len, size_t pos, int* out_width);
extern size_t utf8_prev_char(const char* s, size_t pos);
extern int utf8_display_width(const char* s, size_t len);
extern int sb_append_clipped(sbuf_t* dst, const char* plain, int max_cols);
extern int sb_append_clipped_ellipsis(sbuf_t* dst, const char* plain, int max_cols);
extern void tui_utf8_trim_incomplete_tail(char* buf);
extern void tui_sanitize_plain(const char* src, size_t len, sbuf_t* out, bool keep_newlines);

/* ── Composer wrap line (byte range within the input buffer) ──────────── */

typedef struct {
    size_t start;
    size_t end;
} coding_tui_render_comp_line_t;

/* ── Rendered line list ───────────────────────────────────────────────── */

typedef struct {
    char*    text;
    bool     soft_wrapped;
    uint16_t prefix_cols;
} vline_t;

typedef struct {
    vline_t* items;
    size_t   count;
    size_t   cap;
} vlines_t;

extern void vl_push_owned(vlines_t* vl, char* s);
extern void vl_push_owned_ex(vlines_t* vl, char* s, bool soft_wrapped, uint16_t prefix_cols);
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
    bool         always_preview;
    bool         shell_ok;          /* shell-family tool exited 0 (inline exit badge + stdout head preview) */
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

typedef struct tui_app_struct {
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
    char                 service_tier[16];
    char                 reasoning_summary[16];
    char                 personality[24];
    ai_sandbox_mode_t    sandbox;
    bool                 restore_sandbox_after_turn;
    ai_sandbox_mode_t    saved_sandbox_before_turn;
    ai_approval_policy_t approval;
    int                  max_turns;
    pico_task_limits_cfg_t task_limits;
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
    bool          web_mode;
    bool          compact_mode;
    char          active_web_tool[32];
    sbuf_t        active_web_arg;
    bool          active_web_raw;
    size_t        active_web_entry_idx;
    char          compact_focus[512];
    bool          turn_plan_active;
    bool          has_running_subagents;
    char          turn_ignored_sa_ids[CODING_SUBAGENT_MAX_SLOTS][32];
    size_t        turn_ignored_sa_count;
    char          active_plan_json[4096];
    bool          turn_had_patch_success;
    bool          last_turn_was_cancelled;
    bool          last_turn_failed;
    sbuf_t        last_failed_prompt;
    sbuf_t        last_failed_display_prompt;
    char          last_failed_images[AI_VISION_MAX_IMAGES][PATH_MAX];
    size_t        last_failed_image_count;
    /* Per-slot pasted marker for last_failed_images (mirrors pending_image_pasted). */
    bool          last_failed_image_pasted[AI_VISION_MAX_IMAGES];
    size_t        last_failed_history_len;
    pthread_t     turn_thread;
    bool          turn_thread_valid;
    volatile bool turn_cancel;
    time_t        turn_start_sec;
    int64_t       turn_started_ms;
    bool          enable_web_search;
    bool          plan_mode;
    bool          enable_subagents;
    bool          enable_memories;
    char          subagent_auto_mode[16];
    int           auto_compact_pct;
    bool          enable_bell;
    bool          mouse_scroll_enabled;
    bool          no_alt_screen;
    bool          history_disabled;
    char          notify_cmd[512];
    char          pending_images[AI_VISION_MAX_IMAGES][PATH_MAX];
    size_t        pending_image_count;
    /* Per-slot marker: true for clipboard-pasted session-temp files (removed
     * on clear/shutdown), false for user files attached via /image <path>. */
    bool          pending_image_pasted[AI_VISION_MAX_IMAGES];
    /* Session temp dir holding pasted images (empty when none pasted). */
    char          clip_image_dir[PATH_MAX];
    int           spinner_idx;
    char          active_status_text[160];
    char          active_plan_summary[160];
    sbuf_t        active_prompt;
    sbuf_t        active_display_prompt;
    sbuf_t        active_shell_cmd;
    sbuf_t        queued_prompt;
    sbuf_t        steer_prompt;
    char          theme[24];
    char          theme_before_modal[24];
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
    int     session_cached_tokens;
    int     last_cached_tokens;
    int     session_reasoning_tokens;
    int     compact_count;
    int     session_completion_tokens;
    int     session_total_tokens;
    int     session_tool_calls;
    double  session_cost;
    int     turn_count;
    bool    is_worktree;
    char    worktree_base_repo[PATH_MAX];
    char    worktree_name[128];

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

    /* Last-rendered transcript viewport geometry (protected by state_lock) */
    int  view_top_row;
    int  view_rows;
    int  view_start_line;
    int  view_total_lines;
    bool view_has_scroll_bar;

    /* Mouse drag selection state (protected by state_lock) */
    bool    sel_active;
    bool    sel_dragging;
    bool    sel_in_composer;
    int     sel_anchor_line;
    int     sel_anchor_col;
    int     sel_end_line;
    int     sel_end_col;
    int64_t sel_last_click_ms;
    int     sel_last_click_line;
    int     sel_last_click_col;
    int     sel_click_count;

    /* Last-rendered composer geometry + wrap layout for composer selection */
    int   comp_first_row;
    int   comp_pfx_w;
    int   comp_avail;
    int   comp_total_clines;
    int   comp_vis_clines;
    int   comp_scroll;
    bool  comp_buffered;
    size_t comp_line_start[128];
    size_t comp_line_end[128];

    /* Transient footer toast (e.g. "Copied 42 chars") */
    char    toast_msg[128];
    int64_t toast_until_ms;

    /* Async system clipboard worker (protected by state_lock) */
    pthread_t   clip_thread;
    bool        clip_thread_valid;
    bool        clip_worker_running;
    const char* clip_pending_cmd;
    char*       clip_pending_text;
    size_t      clip_pending_len;
    size_t      clip_pending_chars;
    uint64_t    clip_req_seq;

    /* Async clipboard-image paste worker (protected by state_lock) */
    pthread_t clip_image_thread;
    bool      clip_image_thread_valid;
    bool      clip_image_busy;
    uint64_t  clip_image_req_seq;
} tui_app_t;

static inline const tui_theme_t*
tui_theme_for_app(const tui_app_t* app)
{
    return tui_theme_get(app ? app->theme : NULL);
}

extern void tui_wake(tui_app_t* app);
/* Clipboard image paste (coding_tui_clipboard_image.c): fetch the system
 * clipboard image on a worker thread and register it as a pending attachment.
 * Shutdown joins the worker and removes session-temp images. */
extern void         tui_paste_clip_image(tui_app_t* app);
extern void*        tui_clip_image_worker(void* arg);
extern void         tui_clip_image_shutdown(tui_app_t* app);
extern void         tui_clip_image_clear_pasted_locked(tui_app_t* app);
/**
 * Append one transcript entry. Returns SIZE_MAX when the entry could not be
 * added (entries array realloc failed); callers dereferencing the index MUST
 * check for this sentinel instead of indexing entries[] with it.
 */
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
extern size_t tui_count_utf8_chars(const char* s, size_t len);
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

/* ── Additional helpers & lines ───────────────────────────────────────── */

extern void vl_push_wrapped_cont(vlines_t* vl, const char* first_prefix, const char* cont_prefix, const char* style, const char* text, int max_cols);
extern void vl_push_wrapped(vlines_t* vl, const char* prefix, const char* style, const char* text, int max_cols);
extern void vl_push_wrapped_styled_cont(vlines_t* vl, const char* first_prefix, const char* cont_prefix, const char* prefix_style, const char* styled_text, int max_cols);
extern void vl_push_wrapped_styled(vlines_t* vl, const char* prefix, const char* prefix_style, const char* styled_text, int max_cols);
extern bool tui_is_running(tui_app_t* app);
extern const char* tui_sandbox_backend_label(const tui_app_t* app);
extern void tui_push_history(tui_app_t* app, const char* line);
extern bool tui_shell_escape_single_quoted(const char* src, char* out, size_t cap);
extern void tui_apply_mouse_scroll_seq(bool enabled);
extern void tui_enter_raw_screen(bool enable_mouse_scroll, bool use_alt_screen);
extern void tui_update_winsize(tui_app_t* app);

/* ── Runtime callbacks ────────────────────────────────────────────────── */

extern void tui_on_text_chunk(const char* chunk, void* udata);
extern void tui_on_thinking_chunk(const char* chunk, void* udata);
extern void tui_on_tool_call(const char* id, const char* name, const char* args_json, void* udata);
extern void tui_on_tool_result(const char* id, const char* name, const char* result_json, void* udata);
extern void tui_on_tool_output_chunk(const char* call_id, const char* stream, const char* chunk, void* udata);
extern void tui_on_file_diff(const char* call_id, const char* path, const char* diff_text, void* udata);
extern void tui_on_plan_update(const char* call_id, const char* plan_json, void* udata);
extern void tui_on_subagent_event(const char* event_type, const coding_subagent_info_t* info, const char* detail, void* udata);
extern int tui_on_approval_request(const ai_approval_request_t* req, ai_approval_decision_t* out_decision, char* out_feedback, size_t feedback_cap, void* udata);
extern int tui_on_user_input_request(const char* call_id, const char* questions_json, char* out_answers_json, size_t answers_cap, void* udata);
extern bool tui_on_steer_poll(char* out_msg, size_t cap, void* udata);
extern void tui_on_compact(const char* trigger, const char* strategy, size_t messages_compacted, size_t tokens_before, size_t tokens_after, const char* summary, void* udata);
extern void tui_on_segment(int segment_completed, int max_segments, int segment_iterations, int total_iterations, const ai_runtime_stats_t* stats, void* udata);
extern void tui_on_error(const ai_runtime_status_t* status, void* udata);
extern void tui_on_retry(int attempt, int max_retries, int delay_ms, const char* reason, void* udata);
extern void tui_on_done(const ai_runtime_stats_t* stats, void* udata);

/* ── Workers ──────────────────────────────────────────────────────────── */

extern void tui_join_previous_worker(tui_app_t* app);
extern void* tui_turn_worker(void* arg);
extern void* tui_shell_worker(void* arg);
extern void tui_start_turn(tui_app_t* app, const char* prompt);
extern void tui_retry_last_failed_turn(tui_app_t* app);
extern void tui_start_shell(tui_app_t* app, const char* cmd);
extern void tui_start_compact(tui_app_t* app, const char* focus);

/* ── Web tools (coding_tui_web.c) ─────────────────────────────────────── */

extern const char* tui_web_status_label(const tui_app_t* app, char* buf, size_t cap);
extern void tui_format_web_tool_output(const char* name, const char* result_json, sbuf_t* out);
extern void tui_start_web_tool(tui_app_t* app, const char* tool_name, const char* arg_text, bool raw_mode);
extern bool tui_handle_slash_web_and_tools(tui_app_t* app, const char* line);

/* ── Modals ───────────────────────────────────────────────────────────── */

extern void tui_modal_close(tui_app_t* app);
extern void tui_modal_push(tui_app_t* app, const char* label, const char* desc, const char* value, const char* extra, bool active);
extern void tui_modal_fill_features(tui_app_t* app, int keep_sel);
extern int tui_modal_filtered_indices(const tui_app_t* app, int* out_idx, int max_out);
extern void tui_modal_open_models(tui_app_t* app);
extern void tui_modal_open_resume(tui_app_t* app);
extern void tui_modal_open_approvals(tui_app_t* app);
extern void tui_modal_open_effort(tui_app_t* app);
extern void tui_modal_open_hist_search(tui_app_t* app);
extern void tui_modal_open_skills(tui_app_t* app);
extern void tui_modal_open_mcp(tui_app_t* app);
extern void tui_modal_open_personality(tui_app_t* app);
extern void tui_modal_open_theme(tui_app_t* app);
extern void tui_modal_open_statusline(tui_app_t* app);
extern void tui_modal_open_find(tui_app_t* app);
extern void tui_modal_open_features(tui_app_t* app);
extern void tui_toggle_feature_item(tui_app_t* app, const char* feat, int keep_sel);
extern void tui_modal_open_prompts(tui_app_t* app);
extern void tui_modal_open_rewind(tui_app_t* app);
extern void tui_derive_exec_rule_prefix(const char* command, char* out, size_t cap);
extern void tui_reload_exec_policy_from_disk(tui_app_t* app);
extern void tui_modal_apply_selected(tui_app_t* app);

/* ── Slash commands ───────────────────────────────────────────────────── */

extern bool is_exact_slash_cmd(const char* line);
extern void tui_request_cancel_active(tui_app_t* app, bool add_notice);
extern void tui_handle_slash(tui_app_t* app, const char* line);
extern bool tui_handle_slash_ops(tui_app_t* app, const char* line);
extern bool tui_handle_slash_extra(tui_app_t* app, const char* line);
extern bool tui_handle_slash_runtime(tui_app_t* app, const char* line);
extern void tui_submit_input(tui_app_t* app);

/* ── Rendering ────────────────────────────────────────────────────────── */

extern void tui_render_banner_card(vlines_t* vl, const tui_app_t* app, int max_cols);
extern void tui_render_diff_lines(vlines_t* vl, const char* title, const char* diff, int max_cols, bool expand, const tui_theme_t* th);
extern void tui_render_plan_lines(vlines_t* vl, const char* plan_json, int max_cols, const tui_theme_t* th);
extern void tui_render_assistant_markdown(vlines_t* vl, const char* text, int max_cols, bool show_header, const tui_theme_t* th);
extern void tui_render_thinking_block(vlines_t* vl, tui_entry_t* e, const tui_app_t* app, size_t idx, int cols, bool expand, const tui_theme_t* th);
extern void tui_code_render_block(vlines_t* vl, const char* src, size_t len, const char* lang,
                                 bool complete, int max_cols, const tui_theme_t* th);
extern void tui_code_format_line(const char* line, size_t len, const char* lang, sbuf_t* out,
                                const tui_theme_t* th);
extern void   tui_tr_ensure_blank_sep(vlines_t* vl);
extern void   tui_tr_sanitize_single_line(const char* src, sbuf_t* out);
extern void   tui_format_run_checks_output(const char* result_json, sbuf_t* out);
extern size_t tui_render_try_exploration_group(tui_app_t*         app,
                                               size_t             start_idx,
                                               vlines_t*          vl,
                                               int                cols,
                                               bool               expand,
                                               bool*              agent_header_shown,
                                               int*               prev_block,
                                               const tui_theme_t* th);
extern void   tui_render_tool_entry(const tui_app_t*   app,
                                    const tui_entry_t* e,
                                    vlines_t*          vl,
                                    int                cols,
                                    bool               expand,
                                    const tui_theme_t* th);
extern void tui_render_build_overlay_lines_locked(tui_app_t*         app,
                                                  vlines_t*          ap_lines,
                                                  int                cols,
                                                  const tui_theme_t* th,
                                                  int*               out_ap_fb_cursor_col);
extern void tui_render_build_transcript_lines_locked(tui_app_t* app,
                                                     vlines_t*  vl,
                                                     int        cols,
                                                     bool       show_think,
                                                     bool       expand);
extern void tui_render_build_dock_lines_locked(const tui_app_t*              app,
                                               const coding_subagent_info_t* sa_infos,
                                               size_t                        sa_count,
                                               vlines_t*                     dock_lines,
                                               int                           cols,
                                               int                           max_rows,
                                               int                           spinner_idx,
                                               bool*                         out_shows_plan,
                                               bool*                         out_has_running_sa);
extern void tui_render_frame(tui_app_t* app);

/* ── Input events, editing & dispatch ─────────────────────────────────── */

typedef enum {
    EV_NONE = 0,
    EV_CHAR,
    EV_ENTER,
    EV_NEWLINE,
    EV_TAB,
    EV_SHIFT_TAB,
    EV_BACKSPACE,
    EV_DELETE,
    EV_ESC,
    EV_UP,
    EV_DOWN,
    EV_LEFT,
    EV_RIGHT,
    EV_WORD_LEFT,
    EV_WORD_RIGHT,
    EV_DELETE_WORD_LEFT,
    EV_DELETE_WORD_RIGHT,
    EV_ALT_UP,
    EV_ALT_DOWN,
    EV_SCROLL_UP_LINE,
    EV_SCROLL_DOWN_LINE,
    EV_HOME,
    EV_END,
    EV_PGUP,
    EV_PGDN,
    EV_CTRL_A,
    EV_CTRL_B,
    EV_CTRL_C,
    EV_CTRL_D,
    EV_CTRL_E,
    EV_CTRL_F,
    EV_CTRL_G,
    EV_CTRL_K,
    EV_CTRL_L,
    EV_CTRL_N,
    EV_CTRL_O,
    EV_CTRL_P,
    EV_CTRL_R,
    EV_CTRL_T,
    EV_CTRL_U,
    EV_CTRL_V,
    EV_CTRL_W,
    EV_CTRL_Y,
    EV_CTRL_Z,
    EV_ALT_M,
    EV_ALT_R,
    EV_ALT_V,
    EV_MOUSE_WHEEL_UP,
    EV_MOUSE_WHEEL_DOWN,
    EV_MOUSE_LEFT_DOWN,
    EV_MOUSE_LEFT_DRAG,
    EV_MOUSE_LEFT_UP,
    EV_MOUSE_OTHER,
    EV_PASTE_START,
    EV_PASTE_END,
    EV_FOCUS_IN,
    EV_FOCUS_OUT,
    EV_UNKNOWN_SEQ
} tui_ev_kind_t;

typedef struct {
    tui_ev_kind_t kind;
    char          utf8[8];
    size_t        utf8_len;
    int           mouse_btn;
    int           mouse_col; /* 1-based terminal column */
    int           mouse_row; /* 1-based terminal row */
} tui_event_t;

extern void tui_insert_bytes(tui_app_t* app, const char* bytes, size_t n);
extern void tui_delete_prev_char(tui_app_t* app);
extern void tui_delete_curr_char(tui_app_t* app);
extern void tui_resolve_approval(tui_app_t* app, ai_approval_decision_t dec, const char* feedback);
extern void tui_scroll_by(tui_app_t* app, int delta);
extern void tui_history_move(tui_app_t* app, int dir);
extern bool tui_move_cursor_vertical(tui_app_t* app, int dir);
extern void tui_accept_popup(tui_app_t* app);
extern int64_t elapsed_ms_since(const struct timespec* since);
extern size_t tui_decode_escape_seq(const char* buf, size_t len, tui_event_t* ev, bool flush_esc);
extern size_t tui_decode_one_event(tui_app_t* app, const char* buf, size_t len, tui_event_t* ev, bool flush_esc);
extern void tui_move_word_left(tui_app_t* app);
extern void tui_move_word_right(tui_app_t* app);
extern void tui_delete_next_word(tui_app_t* app);
extern void tui_open_external_editor(tui_app_t* app);
extern void tui_suspend_to_shell(tui_app_t* app);
extern void tui_process_in_buf(tui_app_t* app, bool flush_esc);
extern void tui_handle_input_buf(tui_app_t* app, const char* buf, size_t n);

/* ── Mouse selection & clipboard (coding_tui_selection.c) ─────────────── */

extern void tui_sel_clear_locked(tui_app_t* app);
extern void tui_sel_clear(tui_app_t* app);
extern void tui_sel_normalize(int l0, int c0, int l1, int c1, int* out_l0, int* out_c0, int* out_l1, int* out_c1);
extern void tui_sel_append_highlighted_line(sbuf_t* dst, const char* ansi_line, int sel_c0, int sel_c1);
extern void tui_sel_extract_text(const vlines_t* vl, int l0, int c0, int l1, int c1, sbuf_t* out);
extern bool tui_sel_find_word_bounds(const char* ansi_line, int click_col, int* out_c0, int* out_c1);
extern bool tui_copy_to_clipboard(const char* text, size_t len, bool* out_sys_copied);
extern void tui_copy_to_clipboard_async(tui_app_t* app, const char* text, size_t len, size_t char_count);
extern void tui_clip_shutdown(tui_app_t* app);
extern void tui_sel_on_mouse_down(tui_app_t* app, int col, int row);
extern void tui_sel_on_mouse_drag(tui_app_t* app, int col, int row);
extern void tui_sel_on_mouse_up(tui_app_t* app, int col, int row);

/* ── Composer input-area selection (coding_tui_selection_composer.c) ───── */

extern void tui_sel_comp_snapshot_locked(tui_app_t*                          app,
                                         int                                 comp_first_row,
                                         int                                 pfx_w,
                                         int                                 comp_avail,
                                         const coding_tui_render_comp_line_t* clines,
                                         int                                 total_clines,
                                         int                                 vis_clines,
                                         int                                 comp_scroll);
extern void tui_sel_comp_render_line(sbuf_t*            frame,
                                     const tui_app_t*   app,
                                     const tui_theme_t* th,
                                     int                disp_row,
                                     int                is_first,
                                     const char*        prompt_pfx,
                                     int                pfx_w,
                                     int                comp_avail_arg,
                                     const char*        comp_text,
                                     size_t             comp_len,
                                     bool               show_placeholder);
extern char* tui_sel_comp_extract_locked(tui_app_t* app);
extern bool  tui_sel_comp_hit(const tui_app_t* app, int row);
extern void  tui_sel_comp_on_down(tui_app_t* app, int vcol, int disp_row);
extern void  tui_sel_comp_on_drag(tui_app_t* app, int vcol, int disp_row);
extern void  tui_sel_comp_on_up(tui_app_t* app, int vcol, int disp_row);

/* ── Entry point ──────────────────────────────────────────────────────── */

int pico_tui_run(const pico_tui_options_t* opts);

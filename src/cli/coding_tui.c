#include "cli/coding_tui.h"
#include "cli/coding_config.h"
#include "cli/coding_session.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/coding_bg_proc.h"
#include "services/ai/coding/coding_compact.h"
#include "services/ai/coding/coding_context.h"
#include "services/ai/coding/coding_hooks.h"
#include "services/ai/coding/coding_image.h"
#include "services/ai/coding/coding_local_mcp.h"
#include "services/ai/coding/coding_subagent.h"
#include "services/ai/coding/coding_prompts.h"
#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/coding/coding_skills.h"
#include "services/ai/coding/coding_types.h"
#include "services/ai/model/provider.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/web_search_tool.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

/* -------------------------------------------------------------------------- */
/* ANSI style helpers                                                         */
/* -------------------------------------------------------------------------- */

#define ANSI_RESET       "\x1b[0m"
#define ANSI_BOLD        "\x1b[1m"
#define ANSI_DIM         "\x1b[2m"
#define ANSI_RED         "\x1b[31m"
#define ANSI_GREEN       "\x1b[32m"
#define ANSI_YELLOW      "\x1b[33m"
#define ANSI_BLUE        "\x1b[34m"
#define ANSI_MAGENTA     "\x1b[35m"
#define ANSI_CYAN        "\x1b[36m"
#define ANSI_WHITE       "\x1b[37m"
#define ANSI_BG_HEADER   "\x1b[48;5;236m"
#define ANSI_BG_SELECTED "\x1b[48;5;24m"
#define ANSI_BG_HINT     "\x1b[48;5;235m"
#define ANSI_BG_CODE     "\x1b[48;5;235m"
#define ANSI_CLEAR_EOL   "\x1b[K"
#define ANSI_HOME        "\x1b[H"
#define ANSI_HIDE_CURSOR "\x1b[?25l"
#define ANSI_SHOW_CURSOR "\x1b[?25h"
#define ANSI_SYNC_BEGIN  "\x1b[?2026h"
#define ANSI_SYNC_END    "\x1b[?2026l"

#define TUI_MAX_INPUT_HIST   128
#define TUI_MAX_ENTRIES      1024
#define TUI_TOOL_OUT_LIMIT   262144
#define TUI_MAX_POPUP_ITEMS  6
#define TUI_MAX_COMPOSER_ROW 6
#define TUI_IN_BUF_CAP       512
#define TUI_ESC_TIMEOUT_MS   30
#define TUI_MAX_SEQ_LEN      48

/* -------------------------------------------------------------------------- */
/* Dynamic string buffer                                                      */
/* -------------------------------------------------------------------------- */

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} sbuf_t;

static void
sb_reserve(sbuf_t* b, size_t extra)
{
    if (b->len + extra + 1 <= b->cap) {
        return;
    }
    size_t ncap = (b->cap == 0) ? 1024 : b->cap * 2;
    while (ncap < b->len + extra + 1) {
        ncap *= 2;
    }
    char* nb = (char*)realloc(b->data, ncap);
    if (!nb) {
        return;
    }
    b->data = nb;
    b->cap = ncap;
}

static void
sb_append_n(sbuf_t* b, const char* s, size_t n)
{
    if (!s || n == 0) {
        return;
    }
    sb_reserve(b, n);
    if (b->len + n + 1 > b->cap) {
        return;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void
sb_append(sbuf_t* b, const char* s)
{
    if (s) {
        sb_append_n(b, s, strlen(s));
    }
}

static void
sb_printf(sbuf_t* b, const char* fmt, ...)
{
    char    tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    if ((size_t)n < sizeof(tmp)) {
        sb_append_n(b, tmp, (size_t)n);
        return;
    }
    char* heap = (char*)malloc((size_t)n + 1);
    if (!heap) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(heap, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb_append_n(b, heap, (size_t)n);
    free(heap);
}

static void
sb_clear(sbuf_t* b)
{
    b->len = 0;
    if (b->data) {
        b->data[0] = '\0';
    }
}

static void
sb_free(sbuf_t* b)
{
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

/* -------------------------------------------------------------------------- */
/* UTF-8 display width & ANSI-safe clipping/wrapping helpers                  */
/* -------------------------------------------------------------------------- */

static size_t
utf8_next_char(const char* s, size_t len, size_t pos, int* out_width)
{
    if (pos >= len) {
        if (out_width) {
            *out_width = 0;
        }
        return pos;
    }
    unsigned char c = (unsigned char)s[pos];
    if (c < 0x80) {
        if (out_width) {
            *out_width = (c == '\t') ? 4 : (c < 0x20 || c == 0x7f ? 0 : 1);
        }
        return pos + 1;
    }
    wchar_t   wc = 0;
    mbstate_t mbs;
    memset(&mbs, 0, sizeof(mbs));
    size_t consumed = mbrtowc(&wc, s + pos, len - pos, &mbs);
    if (consumed == (size_t)-1 || consumed == (size_t)-2 || consumed == 0) {
        size_t adv = 1;
        while (pos + adv < len && ((unsigned char)s[pos + adv] & 0xC0) == 0x80) {
            adv++;
        }
        if (out_width) {
            *out_width = 1;
        }
        return pos + adv;
    }
    int w = wcwidth(wc);
    if (w < 0) {
        w = 0;
    }
    if (out_width) {
        *out_width = w;
    }
    return pos + consumed;
}

static size_t
utf8_prev_char(const char* s, size_t pos)
{
    if (pos == 0) {
        return 0;
    }
    size_t p = pos - 1;
    while (p > 0 && ((unsigned char)s[p] & 0xC0) == 0x80) {
        p--;
    }
    return p;
}

static int
utf8_display_width(const char* s, size_t len)
{
    int    w = 0;
    size_t pos = 0;
    while (pos < len) {
        int    cw = 0;
        size_t next = utf8_next_char(s, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        w += cw;
        pos = next;
    }
    return w;
}

static int
sb_append_clipped(sbuf_t* dst, const char* plain, int max_cols)
{
    if (!plain || max_cols <= 0) {
        return 0;
    }
    size_t len = strlen(plain);
    size_t pos = 0;
    int    col = 0;
    while (pos < len) {
        if (plain[pos] == '\n' || plain[pos] == '\r') {
            break;
        }
        if (plain[pos] == '\t') {
            int take = (max_cols - col < 4) ? (max_cols - col) : 4;
            if (take <= 0) {
                break;
            }
            for (int k = 0; k < take; k++) {
                sb_append_n(dst, " ", 1);
            }
            col += take;
            pos++;
            continue;
        }
        if ((unsigned char)plain[pos] < 0x20 || (unsigned char)plain[pos] == 0x7f) {
            pos++;
            continue;
        }
        int    cw = 0;
        size_t next = utf8_next_char(plain, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        if (col + cw > max_cols) {
            break;
        }
        sb_append_n(dst, plain + pos, next - pos);
        col += cw;
        pos = next;
    }
    return col;
}

/* Strip ANSI CSI/OSC/escape sequences and control bytes from untrusted plain text;
 * expand tabs to 4 spaces and normalize CRLF/CR to LF. */
static void
tui_sanitize_plain(const char* src, size_t len, sbuf_t* out, bool keep_newlines)
{
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\x1b') {
            if (i + 1 < len) {
                unsigned char n1 = (unsigned char)src[i + 1];
                if (n1 == '[') {
                    size_t j = i + 2;
                    while (j < len && ((unsigned char)src[j] < 0x40 || (unsigned char)src[j] > 0x7e)) {
                        j++;
                    }
                    i = (j < len) ? (j + 1) : len;
                    continue;
                }
                if (n1 == ']') {
                    size_t j = i + 2;
                    while (j < len) {
                        if (src[j] == '\x07') {
                            j++;
                            break;
                        }
                        if (src[j] == '\x1b' && j + 1 < len && src[j + 1] == '\\') {
                            j += 2;
                            break;
                        }
                        j++;
                    }
                    i = j;
                    continue;
                }
                if (n1 == '(' || n1 == ')' || n1 == '*' || n1 == '+' || n1 == 'O') {
                    i = (i + 2 < len) ? (i + 3) : len;
                    continue;
                }
                i += 2;
                continue;
            }
            i++;
            continue;
        }
        if (c == '\t') {
            sb_append_n(out, "    ", 4);
            i++;
            continue;
        }
        if (c == '\r') {
            if (keep_newlines) {
                sb_append_n(out, "\n", 1);
            }
            if (i + 1 < len && src[i + 1] == '\n') {
                i++;
            }
            i++;
            continue;
        }
        if (c == '\n') {
            if (keep_newlines) {
                sb_append_n(out, "\n", 1);
            }
            i++;
            continue;
        }
        if (c < 0x20 || c == 0x7f) {
            i++;
            continue;
        }
        sb_append_n(out, src + i, 1);
        i++;
    }
}

/* -------------------------------------------------------------------------- */
/* Rendered line list                                                         */
/* -------------------------------------------------------------------------- */

typedef struct {
    char* text;
} vline_t;

typedef struct {
    vline_t* items;
    size_t   count;
    size_t   cap;
} vlines_t;

static void
vl_push_owned(vlines_t* vl, char* s)
{
    if (vl->count >= vl->cap) {
        size_t   ncap = (vl->cap == 0) ? 128 : vl->cap * 2;
        vline_t* ni = (vline_t*)realloc(vl->items, ncap * sizeof(vline_t));
        if (!ni) {
            free(s);
            return;
        }
        vl->items = ni;
        vl->cap = ncap;
    }
    vl->items[vl->count++].text = s;
}

static void
vl_free(vlines_t* vl)
{
    for (size_t i = 0; i < vl->count; i++) {
        free(vl->items[i].text);
    }
    free(vl->items);
    vl->items = NULL;
    vl->count = 0;
    vl->cap = 0;
}

static void
vl_push_wrapped(vlines_t*   vl,
                const char* prefix,
                const char* style,
                const char* text,
                int         max_cols)
{
    if (max_cols < 12) {
        max_cols = 12;
    }
    const char* pfx = prefix ? prefix : "";
    const char* sty = style ? style : "";
    const char* raw = text ? text : "";
    sbuf_t      san = {0};
    const char* src = raw;
    if (raw[0] != '\0') {
        tui_sanitize_plain(raw, strlen(raw), &san, true);
        src = san.data ? san.data : "";
    }
    int pfx_w = utf8_display_width(pfx, strlen(pfx));
    int avail = max_cols - pfx_w;
    if (avail < 4) {
        avail = 4;
    }

    if (src[0] == '\0') {
        sbuf_t b = {0};
        sb_printf(&b, "%s%s%s", sty, pfx, ANSI_RESET);
        vl_push_owned(vl, b.data ? b.data : strdup(""));
        sb_free(&san);
        return;
    }

    const char* p = src;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      seg_len = nl ? (size_t)(nl - p) : strlen(p);
        while (seg_len > 0 && p[seg_len - 1] == '\r') {
            seg_len--;
        }

        if (seg_len == 0) {
            sbuf_t b = {0};
            sb_printf(&b, "%s%s%s", sty, pfx, ANSI_RESET);
            vl_push_owned(vl, b.data ? b.data : strdup(""));
        } else {
            size_t pos = 0;
            while (pos < seg_len) {
                size_t start = pos;
                int    cur_w = 0;
                while (pos < seg_len) {
                    int    cw = 0;
                    size_t next = utf8_next_char(p, seg_len, pos, &cw);
                    if (next <= pos) {
                        break;
                    }
                    if (cur_w > 0 && cur_w + cw > avail) {
                        break;
                    }
                    cur_w += cw;
                    pos = next;
                }
                if (pos == start) {
                    pos = utf8_next_char(p, seg_len, pos, NULL);
                }
                sbuf_t b = {0};
                sb_append(&b, sty);
                sb_append(&b, pfx);
                sb_append_n(&b, p + start, pos - start);
                sb_append(&b, ANSI_RESET);
                vl_push_owned(vl, b.data ? b.data : strdup(""));
            }
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    sb_free(&san);
}

/* ANSI-aware wrapper for inline-styled markdown lines (preserves bold/code spans) */
static void
vl_push_wrapped_styled(vlines_t*   vl,
                       const char* prefix,
                       const char* prefix_style,
                       const char* styled_text,
                       int         max_cols)
{
    if (max_cols < 12) {
        max_cols = 12;
    }
    const char* pfx = prefix ? prefix : "";
    const char* psty = prefix_style ? prefix_style : "";
    const char* src = styled_text ? styled_text : "";
    int         pfx_w = utf8_display_width(pfx, strlen(pfx));
    int         avail = max_cols - pfx_w;
    if (avail < 4) {
        avail = 4;
    }

    size_t len = strlen(src);
    size_t pos = 0;
    sbuf_t line = {0};
    int    cur_w = 0;
    bool   started = false;
    char   active_sgr[64] = {0};

    while (pos < len) {
        if (!started) {
            sb_append(&line, psty);
            sb_append(&line, pfx);
            sb_append(&line, ANSI_RESET);
            if (active_sgr[0]) {
                sb_append(&line, active_sgr);
            }
            started = true;
            cur_w = 0;
        }
        if (src[pos] == '\x1b' && pos + 1 < len && src[pos + 1] == '[') {
            size_t j = pos + 2;
            while (j < len && src[j] != 'm') {
                j++;
            }
            if (j < len) {
                size_t slen = j - pos + 1;
                sb_append_n(&line, src + pos, slen);
                if (slen == 4 && memcmp(src + pos, "\x1b[0m", 4) == 0) {
                    active_sgr[0] = '\0';
                } else if (slen < sizeof(active_sgr)) {
                    memcpy(active_sgr, src + pos, slen);
                    active_sgr[slen] = '\0';
                }
                pos = j + 1;
                continue;
            }
        }
        int    cw = 0;
        size_t next = utf8_next_char(src, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        if (cur_w > 0 && cur_w + cw > avail) {
            sb_append(&line, ANSI_RESET);
            vl_push_owned(vl, line.data ? line.data : strdup(""));
            line = (sbuf_t){0};
            started = false;
            continue;
        }
        sb_append_n(&line, src + pos, next - pos);
        cur_w += cw;
        pos = next;
    }

    if (!started) {
        sb_append(&line, psty);
        sb_append(&line, pfx);
    }
    sb_append(&line, ANSI_RESET);
    vl_push_owned(vl, line.data ? line.data : strdup(""));
}

/* -------------------------------------------------------------------------- */
/* Transcript data model & slash commands                                     */
/* -------------------------------------------------------------------------- */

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

static int64_t
tui_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

typedef struct {
    const char* cmd;
    const char* desc;
} slash_cmd_t;

static const slash_cmd_t k_slash_cmds[] = {
    {"/help", "Show keybindings and slash commands"},
    {"/mode ", "plan | edit | auto (Shift+Tab cycles)"},
    {"/approvals", "Open interactive approval/sandbox picker"},
    {"/effort", "Select reasoning effort (auto|low|med|high)"},
    {"/model", "Interactive model picker (or /model <name>)"},
    {"/provider ", "Override active provider id"},
    {"/review", "Review current git diff (/review <ref>)"},
    {"/cwd ", "Switch workspace directory"},
    {"/sandbox ", "read-only | workspace-write | danger-full-access"},
    {"/approval ", "untrusted | on-request | on-failure | never"},
    {"/thinking", "Toggle thinking display & reasoning mode"},
    {"/mouse", "Toggle mouse wheel scrolling (/mouse on|off)"},
    {"/retry", "Retry the last failed model call (Alt+R)"},
    {"/search", "Toggle web_search / fetch_webpage (/search on|off)"},
    {"/image ", "Attach image file for next turn (/image clear)"},
    {"/ps", "List or stop background shell processes"},
    {"/agents", "Manage subagents (/agents defs|auto [off|auto|aggressive]|route <task>|inspect <id>|stop <id|all>)"},
    {"/add-dir ", "Add extra writable directory to sandbox"},
    {"/config", "Show effective runtime configuration"},
    {"/debug-config", "Inspect config layers, rules, docs & trust"},
    {"/diff", "Show git status and diff (/diff <file>)"},
    {"/undo", "Revert file edits from the last N turns"},
    {"/rewind", "Interactive checkpoint rollback (or Esc Esc)"},
    {"/compact", "Compact older conversation history"},
    {"/status", "Show session, token, cost & mode summary"},
    {"/sessions", "List saved sessions (/sessions all)"},
    {"/resume", "Interactive session resume picker"},
    {"/rename ", "Rename current session title"},
    {"/fork", "Fork current session into a new session ID"},
    {"/prompts", "Browse custom prompt templates (/prompts:<name>)"},
    {"/rules", "View/manage persistent exec_policy rules"},
    {"/skills", "Browse local SKILL.md entries and insert $skill"},
    {"/plan", "Switch to read-only PLAN mode (/plan <task>)"},
    {"/personality", "Set communication style (pragmatic|friendly|terse)"},
    {"/features", "Toggle feature flags interactively (/experimental)"},
    {"/hooks", "Show configured lifecycle hooks (SessionStart/PreToolUse/PostToolUse/Stop/...)"},
    {"/steer", "Steer active turn at next tool boundary"},
    {"/find", "Search transcript entries (Ctrl+F)"},
    {"/theme", "Switch TUI theme (codex|nord|mono)"},
    {"/statusline", "Toggle header/footer segments (git|tokens|effort)"},
    {"/mcp", "Inspect, toggle & test local MCP servers"},
    {"/export", "Export conversation to Markdown"},
    {"/copy", "Copy last reply or code block (/copy [code])"},
    {"/init", "Create starter AGENTS.md in workspace"},
    {"/new", "Start a fresh session (alias for /clear)"},
    {"/clear", "Clear conversation and start fresh session"},
    {"/exit", "Quit pico-agent TUI"},
};

#define SLASH_CMD_COUNT (sizeof(k_slash_cmds) / sizeof(k_slash_cmds[0]))

/* -------------------------------------------------------------------------- */
/* Global terminal restore state (async-signal-safe flags + wake pipe)        */
/* -------------------------------------------------------------------------- */

static struct termios        g_orig_termios;
static volatile sig_atomic_t g_term_raw_active = 0;
static volatile sig_atomic_t g_resize_flag = 0;
static volatile sig_atomic_t g_cont_flag = 0;
static volatile sig_atomic_t g_fatal_sig = 0;
static int                   g_wake_write_fd = -1;
static int                   g_orig_stderr_fd = -1;

static void
tui_wake_from_signal(void)
{
    int fd = g_wake_write_fd;
    if (fd >= 0) {
        char    b = 'w';
        ssize_t r = write(fd, &b, 1);
        (void)r;
    }
}

static void
tui_restore_terminal(void)
{
    if (!g_term_raw_active) {
        return;
    }
    g_term_raw_active = 0;
    const char* seq = "\x1b[?2026l\x1b[?2004l\x1b[?1006l\x1b[?1000l\x1b[?1007h\x1b[?25h\x1b[?1049l";
    ssize_t     r = write(STDOUT_FILENO, seq, strlen(seq));
    (void)r;
    if (g_orig_stderr_fd >= 0) {
        (void)dup2(g_orig_stderr_fd, STDERR_FILENO);
        close(g_orig_stderr_fd);
        g_orig_stderr_fd = -1;
    }
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig_termios);
}

static void
tui_sigwinch_handler(int sig)
{
    (void)sig;
    g_resize_flag = 1;
    tui_wake_from_signal();
}

static void
tui_sigcont_handler(int sig)
{
    (void)sig;
    g_cont_flag = 1;
    tui_wake_from_signal();
}

static void
tui_fatal_sig_handler(int sig)
{
    g_fatal_sig = sig;
    tui_wake_from_signal();
}

/* -------------------------------------------------------------------------- */
/* TUI application state                                                      */
/* -------------------------------------------------------------------------- */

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

    /* Workspace & runtime settings */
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

    /* Active worker (agent turn or !shell command) */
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

    /* Stats */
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

    /* Pending blocking approval */
    bool                   approval_pending;
    bool                   approval_resolved;
    ai_approval_request_t  approval_req;
    ai_approval_decision_t approval_decision;
    char                   approval_feedback[512];
    int                    approval_btn_idx;
    bool                   approval_feedback_mode;
    sbuf_t                 feedback_input;

    /* Pending blocking request_user_input overlay */
    pthread_cond_t    user_input_cond;
    bool              user_input_pending;
    bool              user_input_resolved;
    bool              user_input_cancelled;
    tui_ui_question_t ui_questions[3];
    int               ui_q_count;
    int               ui_q_idx;
    int               ui_opt_sel;
    bool              ui_custom_mode;
    sbuf_t            ui_custom_input;
    char              ui_answers[3][512];

    /* Transcript */
    tui_entry_t* entries;
    size_t       entry_count;
    size_t       entry_cap;

    /* Input editor & stateful byte decoder */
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

    /* Popup autocomplete state */
    int   popup_sel;
    char  at_cache_query[256];
    char  at_cache_ws[PATH_MAX];
    bool  at_cache_valid;
    char* at_cache_items[TUI_MAX_POPUP_ITEMS];
    int   at_cache_count;
    char  skill_cache_names[TUI_MAX_POPUP_ITEMS][128];
    char  skill_cache_descs[TUI_MAX_POPUP_ITEMS][160];
    int   skill_cache_count;

    /* Interactive modal picker state */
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

static void
tui_wake(tui_app_t* app)
{
    if (app->wake_pipe[1] >= 0) {
        char    b = 'u';
        ssize_t r = write(app->wake_pipe[1], &b, 1);
        (void)r;
    }
}

static size_t
tui_add_entry_locked(tui_app_t* app, entry_kind_t kind, const char* title, const char* text)
{
    if (app->entry_count >= TUI_MAX_ENTRIES) {
        sb_free(&app->entries[0].text);
        sb_free(&app->entries[0].output);
        memmove(&app->entries[0],
                &app->entries[1],
                (app->entry_count - 1) * sizeof(tui_entry_t));
        app->entry_count--;
        if (app->has_active_asst && app->active_asst_idx > 0) {
            app->active_asst_idx--;
        } else {
            app->has_active_asst = false;
        }
        if (app->has_active_think && app->active_think_idx > 0) {
            app->active_think_idx--;
        } else {
            app->has_active_think = false;
        }
        if (app->active_shell_entry_idx > 0) {
            app->active_shell_entry_idx--;
        }
    }
    if (app->entry_count >= app->entry_cap) {
        size_t       ncap = (app->entry_cap == 0) ? 32 : app->entry_cap * 2;
        tui_entry_t* ne = (tui_entry_t*)realloc(app->entries, ncap * sizeof(tui_entry_t));
        if (!ne) {
            return app->entry_count > 0 ? app->entry_count - 1 : 0;
        }
        app->entries = ne;
        app->entry_cap = ncap;
    }
    size_t idx = app->entry_count++;
    memset(&app->entries[idx], 0, sizeof(tui_entry_t));
    app->entries[idx].kind = kind;
    if (title && title[0]) {
        snprintf(app->entries[idx].title, sizeof(app->entries[idx].title), "%s", title);
    }
    if (text && text[0]) {
        sb_append(&app->entries[idx].text, text);
    }
    app->dirty = true;
    return idx;
}

static void
tui_add_system_msg(tui_app_t* app, const char* text)
{
    pthread_mutex_lock(&app->state_lock);
    tui_add_entry_locked(app, ENTRY_SYSTEM, "", text);
    app->scroll_offset = 0;
    pthread_mutex_unlock(&app->state_lock);
}

static void
tui_add_error_msg(tui_app_t* app, const char* text)
{
    pthread_mutex_lock(&app->state_lock);
    tui_add_entry_locked(app, ENTRY_ERROR, "Error", text);
    app->scroll_offset = 0;
    pthread_mutex_unlock(&app->state_lock);
}

static void
tui_refresh_git_summary(tui_app_t* app)
{
    char branch[128] = {0};
    int  dirty = 0;
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);

    pico_cli_git_summary(ws_copy, branch, sizeof(branch), &dirty);

    pthread_mutex_lock(&app->state_lock);
    snprintf(app->git_branch, sizeof(app->git_branch), "%s", branch);
    app->git_dirty_count = dirty;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
}

static void
tui_save_session_locked(tui_app_t* app)
{
    if (app->ephemeral || !app->history || csilk_json_array_size(app->history) == 0) {
        return;
    }
    pico_cli_session_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    snprintf(meta.id, sizeof(meta.id), "%s", app->session_id);
    if (app->session_title[0]) {
        snprintf(meta.title, sizeof(meta.title), "%s", app->session_title);
    }
    snprintf(meta.workspace_root, sizeof(meta.workspace_root), "%s", app->workspace_root);
    snprintf(meta.provider, sizeof(meta.provider), "%s", app->provider);
    snprintf(meta.model, sizeof(meta.model), "%s", app->model);
    snprintf(meta.reasoning_effort, sizeof(meta.reasoning_effort), "%s", app->reasoning_effort);
    meta.sandbox = app->sandbox;
    meta.approval = app->approval;
    meta.updated_at = (int64_t)time(NULL);
    meta.total_tokens = app->session_total_tokens;
    meta.compact_count = app->compact_count;
    meta.last_prompt_tokens = app->last_prompt_tokens;
    meta.total_cost = app->session_cost;
    pico_cli_session_save(&meta, app->history);
}

static void
tui_add_compact_entry_locked(tui_app_t*  app,
                             const char* trigger,
                             const char* strategy,
                             size_t      msgs_compacted,
                             size_t      tok_before,
                             size_t      tok_after,
                             const char* summary)
{
    char title[128];
    if (strategy && strcmp(strategy, "micro") == 0) {
        snprintf(title,
                 sizeof(title),
                 "Context micro-compacted (%s · %zu tool outputs · ~%zu -> ~%zu tok)",
                 (trigger && trigger[0]) ? trigger : "mid_turn",
                 msgs_compacted,
                 tok_before,
                 tok_after);
    } else {
        snprintf(title,
                 sizeof(title),
                 "Context compacted (%s · %s · %zu msgs · ~%zu -> ~%zu tok)",
                 (trigger && trigger[0]) ? trigger : "manual",
                 (strategy && strategy[0]) ? strategy : "heuristic",
                 msgs_compacted,
                 tok_before,
                 tok_after);
    }
    tui_add_entry_locked(app, ENTRY_COMPACT, title, summary ? summary : "");
}

static void
tui_rebuild_transcript_from_history_locked(tui_app_t* app)
{
    for (size_t i = 0; i < app->entry_count; i++) {
        sb_free(&app->entries[i].text);
        sb_free(&app->entries[i].output);
    }
    app->entry_count = 0;
    app->has_active_asst = false;
    app->has_active_think = false;
    app->scroll_offset = 0;

    if (!app->history || !csilk_json_is_array(app->history)) {
        return;
    }
    size_t n = csilk_json_array_size(app->history);
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* m = csilk_json_array_get(app->history, i);
        const char*   role = m ? csilk_json_get_string(m, "role") : NULL;
        const char*   content = m ? csilk_json_get_string(m, "content") : NULL;
        if (!role || !content) {
            continue;
        }
        csilk_json_t* cmeta = csilk_json_get_object(m, "pico_compact");
        if (cmeta) {
            const char* trig = csilk_json_get_string(cmeta, "trigger");
            const char* strat = csilk_json_get_string(cmeta, "strategy");
            csilk_json_t* mc_v = csilk_json_get(cmeta, "compacted_messages");
            csilk_json_t* tb_v = csilk_json_get(cmeta, "tokens_before");
            csilk_json_t* ta_v = csilk_json_get(cmeta, "tokens_after");
            size_t mc = (mc_v && csilk_json_is_number(mc_v)) ? (size_t)csilk_json_number_value(mc_v) : 0;
            size_t tb = (tb_v && csilk_json_is_number(tb_v)) ? (size_t)csilk_json_number_value(tb_v) : 0;
            size_t ta = (ta_v && csilk_json_is_number(ta_v)) ? (size_t)csilk_json_number_value(ta_v) : 0;
            tui_add_compact_entry_locked(app, trig, strat, mc, tb, ta, content);
        } else if (strcmp(role, "user") == 0) {
            tui_add_entry_locked(app, ENTRY_USER, "You", content);
        } else if (strcmp(role, "assistant") == 0) {
            tui_add_entry_locked(app, ENTRY_ASSISTANT, "Agent", content);
        } else {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", content);
        }
    }
}

static void
tui_clear_at_cache(tui_app_t* app)
{
    for (int i = 0; i < app->at_cache_count; i++) {
        free(app->at_cache_items[i]);
        app->at_cache_items[i] = NULL;
    }
    app->at_cache_count = 0;
    app->at_cache_valid = false;
    app->at_cache_query[0] = '\0';
}

/* Detects active @token immediately preceding app->cursor */
static bool
tui_detect_at_token(const tui_app_t* app, size_t* out_start, size_t* out_end, char* out_query, size_t qcap)
{
    if (!app->input.data || app->cursor == 0) {
        return false;
    }
    const char* s = app->input.data;
    size_t      cur = app->cursor <= app->input.len ? app->cursor : app->input.len;
    size_t      p = cur;
    while (p > 0) {
        unsigned char ch = (unsigned char)s[p - 1];
        if (isspace(ch) || ch == '"' || ch == '\'' || ch == '<' || ch == '>') {
            break;
        }
        if (ch == '@') {
            bool boundary = (p == 1 || isspace((unsigned char)s[p - 2]) ||
                             s[p - 2] == '(' || s[p - 2] == '[' || s[p - 2] == ',');
            if (!boundary) {
                return false;
            }
            size_t qlen = cur - p;
            if (qlen >= qcap) {
                return false;
            }
            if (out_start) {
                *out_start = p - 1;
            }
            if (out_end) {
                *out_end = cur;
            }
            if (out_query) {
                memcpy(out_query, s + p, qlen);
                out_query[qlen] = '\0';
            }
            return true;
        }
        p--;
    }
    return false;
}

static bool
tui_detect_dollar_token(const tui_app_t* app, size_t* out_start, size_t* out_end, char* out_query, size_t qcap)
{
    if (!app->input.data || app->cursor == 0) {
        return false;
    }
    const char* s = app->input.data;
    size_t      cur = app->cursor <= app->input.len ? app->cursor : app->input.len;
    size_t      p = cur;
    while (p > 0) {
        unsigned char ch = (unsigned char)s[p - 1];
        if (isspace(ch) || ch == '"' || ch == '\'' || ch == '<' || ch == '>') {
            break;
        }
        if (ch == '$') {
            bool boundary = (p == 1 || isspace((unsigned char)s[p - 2]) ||
                             s[p - 2] == '(' || s[p - 2] == '[' || s[p - 2] == ',');
            if (!boundary) {
                return false;
            }
            size_t qlen = cur - p;
            if (qlen >= qcap) {
                return false;
            }
            if (out_start) {
                *out_start = p - 1;
            }
            if (out_end) {
                *out_end = cur;
            }
            if (out_query) {
                memcpy(out_query, s + p, qlen);
                out_query[qlen] = '\0';
            }
            return true;
        }
        p--;
    }
    return false;
}

static popup_kind_t
tui_update_popup(tui_app_t* app, int* out_indices, int* out_count)
{
    if (out_count) {
        *out_count = 0;
    }
    if (app->approval_pending || app->user_input_pending || app->popup_dismissed) {
        return POPUP_NONE;
    }
    const char* inp = app->input.data ? app->input.data : "";
    /* Slash command popup */
    if (inp[0] == '/' && strchr(inp, ' ') == NULL && strchr(inp, '\n') == NULL) {
        int cnt = 0;
        for (size_t i = 0; i < SLASH_CMD_COUNT && cnt < TUI_MAX_POPUP_ITEMS; i++) {
            if (strncmp(k_slash_cmds[i].cmd, inp, strlen(inp)) == 0) {
                if (out_indices) {
                    out_indices[cnt] = (int)i;
                }
                cnt++;
            }
        }
        if (cnt > 0) {
            if (app->popup_sel >= cnt) {
                app->popup_sel = 0;
            }
            if (out_count) {
                *out_count = cnt;
            }
            return POPUP_SLASH;
        }
    }
    /* @file popup */
    char query[256] = {0};
    if (tui_detect_at_token(app, NULL, NULL, query, sizeof(query))) {
        if (!app->at_cache_valid || strcmp(app->at_cache_query, query) != 0 ||
            strcmp(app->at_cache_ws, app->workspace_root) != 0) {
            tui_clear_at_cache(app);
            snprintf(app->at_cache_query, sizeof(app->at_cache_query), "%s", query);
            snprintf(app->at_cache_ws, sizeof(app->at_cache_ws), "%s", app->workspace_root);
            app->at_cache_count = (int)pico_cli_find_workspace_files(
                app->workspace_root, query, app->at_cache_items, TUI_MAX_POPUP_ITEMS);
            app->at_cache_valid = true;
            app->popup_sel = 0;
        }
        if (app->at_cache_count > 0) {
            if (app->popup_sel >= app->at_cache_count) {
                app->popup_sel = 0;
            }
            if (out_count) {
                *out_count = app->at_cache_count;
            }
            return POPUP_AT_FILE;
        }
    }
    /* /prompts:<prefix> popup */
    if (app->input.data && strncmp(app->input.data, "/prompts:", 9) == 0 &&
        strchr(app->input.data + 9, ' ') == NULL) {
        const char* pq = app->input.data + 9;
        coding_prompt_meta_t pmetas[64];
        size_t               pn = coding_prompts_discover(app->workspace_root, pmetas, 64);
        int                  pcnt = 0;
        for (size_t i = 0; i < pn && pcnt < TUI_MAX_POPUP_ITEMS; i++) {
            if (!pq[0] || strcasestr(pmetas[i].name, pq) != NULL) {
                snprintf(app->skill_cache_names[pcnt], 128, "%.127s", pmetas[i].name);
                snprintf(app->skill_cache_descs[pcnt], 160, "%.159s", pmetas[i].description);
                pcnt++;
            }
        }
        app->skill_cache_count = pcnt;
        if (pcnt > 0) {
            if (app->popup_sel >= pcnt) {
                app->popup_sel = 0;
            }
            if (out_count) {
                *out_count = pcnt;
            }
            return POPUP_PROMPT;
        }
    }
    /* $skill popup */
    char sk_query[128] = {0};
    if (tui_detect_dollar_token(app, NULL, NULL, sk_query, sizeof(sk_query))) {
        coding_skill_meta_t skills[64];
        size_t              sn = coding_skills_discover(app->workspace_root, skills, 64);
        int                 scnt = 0;
        for (size_t i = 0; i < sn && scnt < TUI_MAX_POPUP_ITEMS; i++) {
            if (!sk_query[0] || strcasestr(skills[i].name, sk_query) != NULL) {
                snprintf(app->skill_cache_names[scnt], 128, "%.127s", skills[i].name);
                snprintf(app->skill_cache_descs[scnt], 160, "%.159s", skills[i].description);
                scnt++;
            }
        }
        app->skill_cache_count = scnt;
        if (scnt > 0) {
            if (app->popup_sel >= scnt) {
                app->popup_sel = 0;
            }
            if (out_count) {
                *out_count = scnt;
            }
            return POPUP_SKILL;
        }
    }
    return POPUP_NONE;
}

static void
tui_cycle_mode(tui_app_t* app)
{
    pthread_mutex_lock(&app->state_lock);
    if (app->sandbox == AI_SANDBOX_READ_ONLY) {
        app->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
        app->approval = AI_APPROVAL_ON_REQUEST;
        app->plan_mode = false;
    } else if (app->approval != AI_APPROVAL_NEVER) {
        app->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
        app->approval = AI_APPROVAL_NEVER;
        app->plan_mode = false;
    } else {
        app->sandbox = AI_SANDBOX_READ_ONLY;
        app->approval = AI_APPROVAL_ON_REQUEST;
        app->plan_mode = true;
    }
    const char* label = (app->sandbox == AI_SANDBOX_READ_ONLY)
                            ? "Mode switched to PLAN (read-only + on-request)"
                            : (app->approval == AI_APPROVAL_NEVER
                                   ? "Mode switched to AUTO (workspace-write + never)"
                                   : "Mode switched to EDIT (workspace-write + on-request)");
    tui_add_entry_locked(app, ENTRY_SYSTEM, "", label);
    app->scroll_offset = 0;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
}

/* -------------------------------------------------------------------------- */
/* Runtime callbacks (invoked on worker thread)                               */
/* -------------------------------------------------------------------------- */

static void
tui_on_text_chunk(const char* chunk, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    if (!chunk || !chunk[0]) {
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    if (!app->has_active_asst || app->active_asst_idx >= app->entry_count ||
        app->entries[app->active_asst_idx].kind != ENTRY_ASSISTANT) {
        if (app->active_asst_acc.len > 0) {
            sb_append(&app->active_asst_acc, "\n\n");
        }
        app->active_asst_idx = tui_add_entry_locked(app, ENTRY_ASSISTANT, "Agent", "");
        app->has_active_asst = true;
    }
    sb_append(&app->active_asst_acc, chunk);
    sb_append(&app->entries[app->active_asst_idx].text, chunk);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static void
tui_on_thinking_chunk(const char* chunk, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    if (!chunk || !chunk[0]) {
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    if (!app->has_active_think || app->active_think_idx >= app->entry_count ||
        app->entries[app->active_think_idx].kind != ENTRY_THINKING) {
        app->active_think_idx = tui_add_entry_locked(app, ENTRY_THINKING, "Thinking", "");
        app->has_active_think = true;
    }
    sb_append(&app->entries[app->active_think_idx].text, chunk);
    snprintf(app->active_status_text, sizeof(app->active_status_text), "Thinking");
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static void
tui_on_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    char       summary[512] = {0};
    pico_cli_format_tool_call(name, args_json, summary, sizeof(summary));

    /* Snapshot target file(s) BEFORE apply_patch modifies them */
    if (name && strcmp(name, "apply_patch") == 0 && args_json && args_json[0]) {
        pthread_mutex_lock(&app->state_lock);
        pico_undo_snapshot_apply_patch_args(&app->undo_stack, app->workspace_root, args_json);
        pthread_mutex_unlock(&app->state_lock);
    }

    pthread_mutex_lock(&app->state_lock);
    app->has_active_asst = false;
    app->has_active_think = false;
    const char* display_name = (name && name[0]) ? name : "tool";
    size_t idx = tui_add_entry_locked(app, ENTRY_TOOL, display_name, "");
    snprintf(app->entries[idx].tool_id, sizeof(app->entries[idx].tool_id), "%s", id ? id : "");
    snprintf(app->entries[idx].args, sizeof(app->entries[idx].args), "%s", summary);
    app->entries[idx].done = false;
    app->entries[idx].started_ms = tui_monotonic_ms();
    app->entries[idx].elapsed_ms = -1;
    snprintf(app->active_status_text,
             sizeof(app->active_status_text),
             "Running %s%s%.60s",
             display_name,
             summary[0] ? ": " : "",
             summary);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static tui_entry_t*
tui_find_tool_entry_locked(tui_app_t* app, const char* call_id, const char* name)
{
    if (call_id && call_id[0]) {
        for (size_t i = app->entry_count; i > 0; i--) {
            tui_entry_t* e = &app->entries[i - 1];
            if (e->kind == ENTRY_TOOL && strcmp(e->tool_id, call_id) == 0) {
                return e;
            }
        }
    }
    if (name && name[0]) {
        for (size_t i = app->entry_count; i > 0; i--) {
            tui_entry_t* e = &app->entries[i - 1];
            if (e->kind == ENTRY_TOOL && !e->done && strcmp(e->title, name) == 0) {
                return e;
            }
        }
    }
    for (size_t i = app->entry_count; i > 0; i--) {
        tui_entry_t* e = &app->entries[i - 1];
        if (e->kind == ENTRY_TOOL && !e->done) {
            return e;
        }
    }
    return NULL;
}

static void
tui_on_tool_output_chunk(const char* call_id, const char* stream, const char* chunk, void* udata)
{
    (void)stream;
    tui_app_t* app = (tui_app_t*)udata;
    if (!chunk || !chunk[0]) {
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    tui_entry_t* e = tui_find_tool_entry_locked(app, call_id, NULL);
    if (e) {
        if (e->output.len < TUI_TOOL_OUT_LIMIT) {
            size_t rem = TUI_TOOL_OUT_LIMIT - e->output.len;
            size_t clen = strlen(chunk);
            sb_append_n(&e->output, chunk, clen < rem ? clen : rem);
        }
        app->dirty = true;
    }
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static void
tui_on_file_diff(const char* call_id, const char* path, const char* diff_text, void* udata)
{
    (void)call_id;
    tui_app_t* app = (tui_app_t*)udata;
    if (!diff_text || !diff_text[0]) {
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    tui_add_entry_locked(app, ENTRY_DIFF, (path && path[0]) ? path : "Diff", diff_text);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static void
tui_on_plan_update(const char* call_id, const char* plan_json, void* udata)
{
    (void)call_id;
    tui_app_t* app = (tui_app_t*)udata;
    if (!plan_json || !plan_json[0]) {
        return;
    }
    char          summary[160] = {0};
    csilk_json_t* parsed = csilk_json_parse(plan_json);
    if (parsed && csilk_json_is_object(parsed)) {
        const csilk_json_t* arr = csilk_json_get_array(parsed, "plan");
        size_t              total = arr ? csilk_json_array_size(arr) : 0;
        size_t              done = 0;
        const char*         active = NULL;
        for (size_t i = 0; i < total; i++) {
            const csilk_json_t* it = csilk_json_array_get(arr, i);
            const char*         st = it ? csilk_json_get_string(it, "status") : NULL;
            const char*         step = it ? csilk_json_get_string(it, "step") : NULL;
            if (st && strcmp(st, "completed") == 0) {
                done++;
            } else if (!active && st && strcmp(st, "in_progress") == 0 && step && step[0]) {
                active = step;
            }
        }
        if (total > 0) {
            if (active) {
                snprintf(summary, sizeof(summary), "Plan %zu/%zu · %.80s", done, total, active);
            } else {
                snprintf(summary, sizeof(summary), "Plan %zu/%zu", done, total);
            }
        }
    }
    csilk_json_free(parsed);

    pthread_mutex_lock(&app->state_lock);
    if (plan_json && plan_json[0]) {
        snprintf(app->active_plan_json, sizeof(app->active_plan_json), "%s", plan_json);
    }
    if (summary[0]) {
        snprintf(app->active_plan_summary, sizeof(app->active_plan_summary), "%s", summary);
    }
    if (app->entry_count > 0 && app->entries[app->entry_count - 1].kind == ENTRY_PLAN) {
        tui_entry_t* pe = &app->entries[app->entry_count - 1];
        sb_clear(&pe->text);
        sb_append(&pe->text, plan_json);
    } else {
        tui_add_entry_locked(app, ENTRY_PLAN, "Plan", plan_json);
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static void
tui_on_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    char       summary[384] = {0};
    bool       is_err = false;
    pico_cli_format_tool_result(name, result_json, summary, sizeof(summary), &is_err);

    pthread_mutex_lock(&app->state_lock);
    if (name && strcmp(name, "apply_patch") == 0 && !is_err) {
        app->turn_had_patch_success = true;
    }
    tui_entry_t* e = tui_find_tool_entry_locked(app, id, name);
    if (e) {
        e->done = true;
        e->is_err = is_err;
        if (e->started_ms > 0) {
            e->elapsed_ms = tui_monotonic_ms() - e->started_ms;
            if (e->elapsed_ms < 0) {
                e->elapsed_ms = 0;
            }
        }
        sb_clear(&e->text);
        sb_append(&e->text, summary);
        snprintf(app->active_status_text, sizeof(app->active_status_text), "Working");
        app->dirty = true;
    }
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static int
tui_on_approval_request(const ai_approval_request_t* req,
                        ai_approval_decision_t*      out_decision,
                        char*                        out_feedback,
                        size_t                       feedback_cap,
                        void*                        udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    if (!req || !out_decision) {
        return -1;
    }

    pthread_mutex_lock(&app->state_lock);
    app->approval_pending = true;
    app->approval_resolved = false;
    app->approval_req = *req;
    app->approval_decision = AI_APPROVAL_DENY;
    app->approval_feedback[0] = '\0';
    app->approval_btn_idx = 0;
    app->approval_feedback_mode = false;
    sb_clear(&app->feedback_input);
    bool ring_bell = app->enable_bell;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    if (ring_bell) {
        ssize_t ignored_b = write(STDOUT_FILENO, "\x07", 1);
        (void)ignored_b;
    }
    tui_wake(app);

    *out_decision = AI_APPROVAL_DENY;
    pthread_mutex_lock(&app->state_lock);
    for (;;) {
        if (app->approval_resolved) {
            *out_decision = app->approval_decision;
            if (out_feedback && feedback_cap > 0) {
                snprintf(out_feedback, feedback_cap, "%s", app->approval_feedback);
            }
            break;
        }
        if (app->turn_cancel || app->quit_requested || g_fatal_sig) {
            *out_decision = AI_APPROVAL_DENY;
            if (out_feedback && feedback_cap > 0) {
                snprintf(out_feedback, feedback_cap, "Cancelled by user");
            }
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&app->approval_cond, &app->state_lock, &ts);
    }
    app->approval_pending = false;
    app->approval_resolved = false;
    app->approval_feedback_mode = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
    return 0;
}

static int
tui_on_user_input_request(const char* call_id,
                          const char* questions_json,
                          char*       out_answers_json,
                          size_t      answers_cap,
                          void*       udata)
{
    (void)call_id;
    tui_app_t* app = (tui_app_t*)udata;
    if (!app || !questions_json || !questions_json[0] || !out_answers_json || answers_cap == 0) {
        return -1;
    }
    csilk_json_t* root = csilk_json_parse(questions_json);
    const csilk_json_t* qarr = root ? csilk_json_get_array(root, "questions") : NULL;
    if (!qarr || !csilk_json_is_array(qarr) || csilk_json_array_size(qarr) == 0) {
        csilk_json_free(root);
        return -1;
    }

    pthread_mutex_lock(&app->state_lock);
    memset(app->ui_questions, 0, sizeof(app->ui_questions));
    memset(app->ui_answers, 0, sizeof(app->ui_answers));
    size_t n = csilk_json_array_size(qarr);
    if (n > 3) {
        n = 3;
    }
    app->ui_q_count = (int)n;
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* q = csilk_json_array_get(qarr, i);
        tui_ui_question_t*  dst = &app->ui_questions[i];
        const char* id = q ? csilk_json_get_string(q, "id") : NULL;
        const char* hdr = q ? csilk_json_get_string(q, "header") : NULL;
        const char* txt = q ? csilk_json_get_string(q, "question") : NULL;
        snprintf(dst->id, sizeof(dst->id), "%s", (id && id[0]) ? id : "q");
        if (!id || !id[0]) {
            snprintf(dst->id, sizeof(dst->id), "q%zu", i + 1);
        }
        snprintf(dst->header, sizeof(dst->header), "%s", (hdr && hdr[0]) ? hdr : dst->id);
        snprintf(dst->question, sizeof(dst->question), "%s", txt ? txt : "");
        const csilk_json_t* opts = q ? csilk_json_get_array(q, "options") : NULL;
        if (opts && csilk_json_is_array(opts)) {
            size_t on = csilk_json_array_size(opts);
            for (size_t oi = 0; oi < on && oi < 6; oi++) {
                const csilk_json_t* o = csilk_json_array_get(opts, oi);
                const char* lb = o ? csilk_json_get_string(o, "label") : NULL;
                const char* ds = o ? csilk_json_get_string(o, "description") : NULL;
                if (lb && lb[0]) {
                    snprintf(dst->opt_labels[dst->opt_count], sizeof(dst->opt_labels[0]), "%s", lb);
                    snprintf(dst->opt_descs[dst->opt_count], sizeof(dst->opt_descs[0]), "%s", ds ? ds : "");
                    dst->opt_count++;
                }
            }
        }
    }
    csilk_json_free(root);
    app->ui_q_idx = 0;
    app->ui_opt_sel = 0;
    app->ui_custom_mode = (app->ui_questions[0].opt_count == 0);
    sb_clear(&app->ui_custom_input);
    app->user_input_pending = true;
    app->user_input_resolved = false;
    app->user_input_cancelled = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);

    int rc = -1;
    pthread_mutex_lock(&app->state_lock);
    for (;;) {
        if (app->user_input_resolved) {
            if (!app->user_input_cancelled) {
                csilk_json_t* ans = csilk_json_object();
                for (int i = 0; i < app->ui_q_count; i++) {
                    csilk_json_add_string(ans, app->ui_questions[i].id, app->ui_answers[i]);
                }
                char* s = csilk_json_serialize(ans, NULL);
                csilk_json_free(ans);
                if (s) {
                    snprintf(out_answers_json, answers_cap, "%s", s);
                    free(s);
                    rc = 0;
                }
            }
            break;
        }
        if (app->turn_cancel || app->quit_requested || g_fatal_sig) {
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&app->user_input_cond, &app->state_lock, &ts);
    }
    app->user_input_pending = false;
    app->user_input_resolved = false;
    app->user_input_cancelled = false;
    app->ui_custom_mode = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
    return rc;
}

static bool
tui_on_steer_poll(char* out_msg, size_t cap, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    if (!app || !out_msg || cap == 0) {
        return false;
    }
    bool got = false;
    pthread_mutex_lock(&app->state_lock);
    if (app->steer_prompt.len > 0 && app->steer_prompt.data) {
        snprintf(out_msg, cap, "%s", app->steer_prompt.data);
        sb_clear(&app->steer_prompt);
        tui_add_entry_locked(app, ENTRY_USER, "You [steer]", out_msg);
        app->scroll_offset = 0;
        app->dirty = true;
        got = true;
    }
    pthread_mutex_unlock(&app->state_lock);
    if (got) {
        tui_wake(app);
    }
    return got;
}

static void
tui_apply_mouse_scroll_seq(bool enabled)
{
    const char* seq = enabled ? "\x1b[?1000h\x1b[?1006h"
                              : "\x1b[?1000l\x1b[?1006l\x1b[?1007h";
    ssize_t     r = write(STDOUT_FILENO, seq, strlen(seq));
    (void)r;
}

static void
tui_on_retry(int attempt, int max_retries, int delay_ms, const char* reason, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    char       smsg[256];
    snprintf(smsg,
             sizeof(smsg),
             "Retrying model call (%d/%d) in %.1fs: %.120s",
             attempt,
             max_retries,
             (double)delay_ms / 1000.0,
             (reason && reason[0]) ? reason : "transient error");
    pthread_mutex_lock(&app->state_lock);
    snprintf(app->active_status_text,
             sizeof(app->active_status_text),
             "Retrying (%d/%d)...",
             attempt,
             max_retries);
    /* Do NOT reset scroll_offset so users inspecting earlier output stay anchored */
    tui_add_entry_locked(app, ENTRY_SYSTEM, "", smsg);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static void
tui_on_error(const ai_runtime_status_t* status, void* udata)
{
    tui_app_t*  app = (tui_app_t*)udata;
    const char* msg = (status && status->detail[0])
                          ? status->detail
                          : ((status && status->message[0]) ? status->message : "Execution error");
    pthread_mutex_lock(&app->state_lock);
    tui_add_entry_locked(app, ENTRY_ERROR, "Error", msg);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static void
tui_on_compact(const char* trigger,
               const char* strategy,
               size_t      messages_compacted,
               size_t      tokens_before,
               size_t      tokens_after,
               const char* summary,
               void*       udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    pthread_mutex_lock(&app->state_lock);
    app->compact_count++;
    if (strategy && strcmp(strategy, "micro") == 0) {
        app->last_prompt_tokens =
            coding_compact_adjust_prompt_tokens(app->last_prompt_tokens, tokens_before, tokens_after);
    } else {
        app->last_prompt_tokens = 0;
    }
    tui_add_compact_entry_locked(
        app, trigger, strategy, messages_compacted, tokens_before, tokens_after, summary);
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static void
tui_on_done(const ai_runtime_stats_t* stats, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    pthread_mutex_lock(&app->state_lock);
    if (stats) {
        app->last_iterations = stats->iterations_done;
        app->last_tool_calls = stats->tool_calls_count;
        app->last_tokens = stats->total_tokens;
        app->last_elapsed_ms = stats->elapsed_ms;
        app->session_prompt_tokens += stats->prompt_tokens;
        if (stats->last_prompt_tokens > 0) {
            app->last_prompt_tokens = stats->last_prompt_tokens;
        }
        app->session_completion_tokens += stats->completion_tokens;
        app->session_total_tokens += stats->total_tokens;
        app->session_tool_calls += stats->tool_calls_count;
        app->session_cost += stats->total_cost;
        app->turn_count++;
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

/* -------------------------------------------------------------------------- */
/* Workers (agent turn + !shell passthrough)                                  */
/* -------------------------------------------------------------------------- */

static void
tui_pop_trailing_user_locked(tui_app_t* app)
{
    if (!app->history || !csilk_json_is_array(app->history)) {
        return;
    }
    size_t n = csilk_json_array_size(app->history);
    if (n == 0) {
        return;
    }
    csilk_json_t* last = csilk_json_array_get(app->history, n - 1);
    const char*   role = last ? csilk_json_get_string(last, "role") : NULL;
    if (role && strcmp(role, "user") == 0) {
        csilk_json_t* next = csilk_json_array();
        for (size_t i = 0; i + 1 < n; i++) {
            csilk_json_t* item = csilk_json_array_get(app->history, i);
            if (item) {
                csilk_json_array_append(next, csilk_json_copy(item));
            }
        }
        csilk_json_free(app->history);
        app->history = next;
    }
}

static const char*
tui_sandbox_backend_label(const tui_app_t* app)
{
    if (!app) {
        return "direct";
    }
    if (app->sandbox == AI_SANDBOX_DANGER_FULL_ACCESS) {
        return "danger-full-access";
    }
    if (app->bwrap_ok) {
        return "bwrap";
    }
    if (app->landlock_ok) {
        return "landlock";
    }
    return "direct";
}

static void
tui_clear_pasted_chunks(tui_app_t* app)
{
    if (!app) {
        return;
    }
    for (size_t i = 0; i < app->pasted_count && i < 8; i++) {
        free(app->pasted_chunks[i]);
        app->pasted_chunks[i] = NULL;
    }
    app->pasted_count = 0;
}

static char*
tui_expand_paste_pills(tui_app_t* app, const char* raw)
{
    if (!raw) {
        return NULL;
    }
    if (!app || app->pasted_count == 0 || strstr(raw, "[Pasted #") == NULL) {
        return strdup(raw);
    }
    sbuf_t out = {0};
    const char* p = raw;
    while (*p) {
        if (strncmp(p, "[Pasted #", 9) == 0) {
            char* end = NULL;
            long  idx = strtol(p + 9, &end, 10);
            if (end && end != p + 9 && *end == ':' && idx >= 1 && (size_t)idx <= app->pasted_count) {
                const char* close_b = strchr(end, ']');
                if (close_b && app->pasted_chunks[idx - 1]) {
                    sb_append(&out, app->pasted_chunks[idx - 1]);
                    p = close_b + 1;
                    continue;
                }
            }
        }
        sb_append_n(&out, p, 1);
        p++;
    }
    return out.data ? out.data : strdup("");
}

static bool
tui_is_exploration_tool_entry(const tui_entry_t* e)
{
    if (!e || e->kind != ENTRY_TOOL || !e->done || e->is_err) {
        return false;
    }
    return (strcmp(e->title, "read_file") == 0 ||
            strcmp(e->title, "list_dir") == 0 ||
            strcmp(e->title, "search_files") == 0 ||
            strcmp(e->title, "find_files") == 0 ||
            strcmp(e->title, "file_outline") == 0);
}

static void*
tui_turn_worker(void* arg)
{
    tui_app_t* app = (tui_app_t*)arg;

    char   ws_copy[PATH_MAX];
    char*  raw_prompt = NULL;
    char*  ss_hook_ctx = NULL;
    char   img_copies[AI_VISION_MAX_IMAGES][PATH_MAX];
    size_t img_cnt = 0;
    char   prov_copy[64] = {0};
    char   mod_copy[128] = {0};
    char   sid_copy_pre[64] = {0};
    char   plan_copy_pre[4096] = {0};
    char   touched_copy_pre[2048] = {0};
    int    ac_pct = 80;
    int    cfg_cw = 0;
    int    last_pt = 0;
    bool   ws_enabled = false;
    csilk_json_t* pre_hcopy = NULL;
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    snprintf(prov_copy, sizeof(prov_copy), "%s", app->provider);
    snprintf(mod_copy, sizeof(mod_copy), "%s", app->model);
    snprintf(sid_copy_pre, sizeof(sid_copy_pre), "%s", app->session_id);
    snprintf(plan_copy_pre, sizeof(plan_copy_pre), "%s", app->active_plan_json);
    if (app->session_start_hook_ctx) {
        ss_hook_ctx = app->session_start_hook_ctx;
        app->session_start_hook_ctx = NULL;
    }
    pico_undo_format_touched_files(&app->undo_stack, touched_copy_pre, sizeof(touched_copy_pre));
    ac_pct = coding_compact_resolve_threshold_pct(app->auto_compact_pct);
    cfg_cw = app->context_window;
    last_pt = app->last_prompt_tokens;
    ws_enabled = app->enable_web_search;
    raw_prompt = strdup(app->active_prompt.data ? app->active_prompt.data : "");
    img_cnt = app->pending_image_count;
    for (size_t ii = 0; ii < img_cnt && ii < AI_VISION_MAX_IMAGES; ii++) {
        snprintf(img_copies[ii], PATH_MAX, "%s", app->pending_images[ii]);
    }
    app->pending_image_count = 0;
    if (ac_pct > 0 && app->history && csilk_json_array_size(app->history) > 4) {
        int    eff_cw = coding_compact_resolve_context_window_for_model(cfg_cw, mod_copy);
        size_t est_tok = coding_compact_estimate_history_tokens(app->history);
        size_t eff_tok = coding_compact_effective_context_tokens(est_tok, last_pt);
        if ((int)((eff_tok * 100) / (size_t)eff_cw) >= ac_pct) {
            pre_hcopy = csilk_json_copy(app->history);
            snprintf(app->active_status_text, sizeof(app->active_status_text), "Auto-compacting context");
            app->dirty = true;
        }
    }
    pthread_mutex_unlock(&app->state_lock);

    if (pre_hcopy) {
        tui_wake(app);
        coding_compact_options_t copts;
        coding_compact_options_init(&copts);
        copts.trigger = CODING_COMPACT_TRIGGER_AUTO;
        copts.provider = prov_copy;
        copts.model = mod_copy;
        copts.workspace_root = ws_copy;
        copts.session_id = sid_copy_pre;
        copts.active_plan_json = plan_copy_pre;
        copts.modified_files_summary = touched_copy_pre;
        copts.context_window = cfg_cw;
        copts.auto_compact_pct = ac_pct;
        copts.keep_min_messages = 4;
        copts.allow_llm = true;
        copts.run_hooks = true;
        copts.cancel_token = &app->turn_cancel;

        coding_compact_result_t cres;
        if (coding_compact_history(&pre_hcopy, &copts, &cres) == 0 && cres.compacted) {
            pthread_mutex_lock(&app->state_lock);
            csilk_json_free(app->history);
            app->history = pre_hcopy;
            app->compact_count++;
            app->last_prompt_tokens = 0;
            tui_add_compact_entry_locked(app,
                                         cres.trigger_name,
                                         cres.strategy_name,
                                         cres.messages_compacted,
                                         cres.tokens_before,
                                         cres.tokens_after,
                                         cres.summary);
            tui_save_session_locked(app);
            snprintf(app->active_status_text, sizeof(app->active_status_text), "Working");
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
            pre_hcopy = NULL;
        } else {
            pthread_mutex_lock(&app->state_lock);
            if (cres.blocked_by_hook) {
                char bmsg[320];
                snprintf(bmsg, sizeof(bmsg), "Auto-compact blocked by PreCompact hook: %s", cres.block_reason);
                tui_add_entry_locked(app, ENTRY_SYSTEM, "", bmsg);
            }
            snprintf(app->active_status_text, sizeof(app->active_status_text), "Working");
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
            csilk_json_free(pre_hcopy);
            pre_hcopy = NULL;
        }
        coding_compact_result_free(&cres);
        tui_wake(app);
    }

    char  ups_block[512] = {0};
    char* prompt_hook_ctx = NULL;
    if (!coding_hooks_run_user_prompt_submit(ws_copy,
                                             sid_copy_pre,
                                             raw_prompt ? raw_prompt : "",
                                             &prompt_hook_ctx,
                                             ups_block,
                                             sizeof(ups_block))) {
        char emsg[640];
        snprintf(emsg,
                 sizeof(emsg),
                 "Prompt blocked by UserPromptSubmit hook: %s",
                 ups_block[0] ? ups_block : "blocked");
        free(raw_prompt);
        free(ss_hook_ctx);
        free(prompt_hook_ctx);
        pthread_mutex_lock(&app->state_lock);
        tui_add_entry_locked(app, ENTRY_ERROR, "", emsg);
        app->turn_running = false;
        app->shell_mode = false;
        app->approval_pending = false;
        app->has_active_asst = false;
        app->has_active_think = false;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        tui_wake(app);
        return NULL;
    }

    char  attached[512] = {0};
    char* prompt_for_retry = strdup(raw_prompt ? raw_prompt : "");
    char* expanded = pico_cli_expand_at_mentions(ws_copy, raw_prompt ? raw_prompt : "", attached, sizeof(attached));
    free(raw_prompt);
    if ((ss_hook_ctx && ss_hook_ctx[0]) || (prompt_hook_ctx && prompt_hook_ctx[0])) {
        size_t need = (expanded ? strlen(expanded) : 0) +
                      (ss_hook_ctx ? strlen(ss_hook_ctx) + 32 : 0) +
                      (prompt_hook_ctx ? strlen(prompt_hook_ctx) + 32 : 0) + 16;
        char* with_hk = (char*)malloc(need);
        if (with_hk) {
            snprintf(with_hk, need, "%s", expanded ? expanded : "");
            if (ss_hook_ctx && ss_hook_ctx[0]) {
                strcat(with_hk, "\n\n[SESSION HOOK CONTEXT]\n");
                strcat(with_hk, ss_hook_ctx);
            }
            if (prompt_hook_ctx && prompt_hook_ctx[0]) {
                strcat(with_hk, "\n\n[PROMPT HOOK CONTEXT]\n");
                strcat(with_hk, prompt_hook_ctx);
            }
            free(expanded);
            expanded = with_hk;
        }
    }
    free(ss_hook_ctx);
    free(prompt_hook_ctx);
    char  sk_attached[256] = {0};
    char* expanded2 = coding_skills_expand_dollar_mentions(
        ws_copy, expanded ? expanded : "", sk_attached, sizeof(sk_attached));
    if (expanded2) {
        free(expanded);
        expanded = expanded2;
    }
    if (img_cnt > 0) {
        const char* img_ptrs[AI_VISION_MAX_IMAGES];
        for (size_t ii = 0; ii < img_cnt; ii++) {
            img_ptrs[ii] = img_copies[ii];
        }
        char* img_analysis = NULL;
        char  verr[256] = {0};
        if (coding_image_analyze_files(img_ptrs,
                                       img_cnt,
                                       "Describe these image(s) carefully for a software engineering task.",
                                       prov_copy,
                                       mod_copy,
                                       &img_analysis,
                                       verr,
                                       sizeof(verr)) == 0 &&
            img_analysis && img_analysis[0]) {
            size_t need = strlen(img_analysis) + (expanded ? strlen(expanded) : 0) + 64;
            char*  with_img = (char*)malloc(need);
            if (with_img) {
                snprintf(with_img,
                         need,
                         "[ATTACHED IMAGES ANALYSIS]\n%s\n\n%s",
                         img_analysis,
                         expanded ? expanded : "");
                free(expanded);
                expanded = with_img;
            }
            char imsg[128];
            snprintf(imsg, sizeof(imsg), "Analyzed %zu attached image(s).", img_cnt);
            tui_add_system_msg(app, imsg);
        } else {
            char imsg[320];
            snprintf(imsg, sizeof(imsg), "Image analysis failed: %s", verr[0] ? verr : "unknown error");
            tui_add_error_msg(app, imsg);
        }
        free(img_analysis);
    }
    if (attached[0]) {
        char info[640];
        snprintf(info, sizeof(info), "Attached context: %s", attached);
        tui_add_system_msg(app, info);
    }
    if (sk_attached[0]) {
        char info[320];
        snprintf(info, sizeof(info), "Invoked skill: %s", sk_attached);
        tui_add_system_msg(app, info);
    }

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    pthread_mutex_lock(&app->state_lock);
    rctx.user_id = 1;
    rctx.session_id = 0;
    rctx.enable_coding_tools = true;
    rctx.enable_web_search = ws_enabled;
    rctx.context_window = coding_compact_resolve_context_window_for_model(
        app->context_window, app->model);
    rctx.auto_compact_pct = app->auto_compact_pct;
    snprintf(rctx.compact_session_id, sizeof(rctx.compact_session_id), "%s", app->session_id);
    snprintf(rctx.active_plan_json, sizeof(rctx.active_plan_json), "%s", app->active_plan_json);
    if (!app->enable_subagents) {
        snprintf(rctx.disallowed_tools,
                 sizeof(rctx.disallowed_tools),
                 "delegate_task,spawn_agent,send_to_agent,wait_agent,list_agents,close_agent");
    }
    if (app->subagent_auto_mode[0]) {
        snprintf(rctx.subagent_auto_mode,
                 sizeof(rctx.subagent_auto_mode),
                 "%s",
                 app->subagent_auto_mode);
    }
    snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", app->workspace_root);
    for (size_t ei = 0;
         ei < app->extra_writable_dir_count && ei < AI_MAX_EXTRA_WRITABLE_DIRS;
         ei++) {
        snprintf(rctx.extra_writable_dirs[ei],
                 sizeof(rctx.extra_writable_dirs[ei]),
                 "%s",
                 app->extra_writable_dirs[ei]);
    }
    rctx.extra_writable_dir_count = app->extra_writable_dir_count;
    rctx.sandbox_mode = app->sandbox;
    rctx.approval_policy = app->approval;
    rctx.plan_mode = app->plan_mode;
    rctx.approval_cache = &app->approval_cache;
    rctx.limits.max_iterations = app->max_turns > 0 ? app->max_turns : AI_CODING_DEFAULT_MAX_TURNS;
    rctx.limits.token_budget = 0;
    rctx.limits.tool_budget = rctx.limits.max_iterations * 6 > 120 ? rctx.limits.max_iterations * 6 : 120;
    rctx.cancel_token = &app->turn_cancel;
    if (app->provider[0]) {
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "%s", app->provider);
    }
    if (app->model[0]) {
        snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", app->model);
    }
    if (app->reasoning_effort[0] && strcmp(app->reasoning_effort, "auto") != 0) {
        snprintf(rctx.reasoning_effort, sizeof(rctx.reasoning_effort), "%s", app->reasoning_effort);
    }
    if (app->enable_thinking) {
        rctx.has_enable_thinking = true;
        rctx.enable_thinking = true;
    }

    size_t pre_turn_hist_len = csilk_json_array_size(app->history);
    pico_undo_begin_turn_git(&app->undo_stack,
                             pre_turn_hist_len,
                             app->active_display_prompt.data ? app->active_display_prompt.data
                                                             : app->active_prompt.data,
                             app->workspace_root);
    app->turn_had_patch_success = false;

    csilk_json_t* umsg = csilk_json_object();
    csilk_json_add_string(umsg, "role", "user");
    csilk_json_add_string(umsg, "content", expanded ? expanded : "");
    csilk_json_array_append(app->history, umsg);
    free(expanded);

    csilk_json_free(rctx.messages);
    rctx.messages = csilk_json_copy(app->history);
    sb_clear(&app->active_asst_acc);
    app->has_active_asst = false;
    app->has_active_think = false;
    pthread_mutex_unlock(&app->state_lock);

    ai_runtime_callbacks_t cbs = {
        .on_text_chunk = tui_on_text_chunk,
        .on_thinking_chunk = tui_on_thinking_chunk,
        .on_tool_call = tui_on_tool_call,
        .on_tool_result = tui_on_tool_result,
        .on_error = tui_on_error,
        .on_retry = tui_on_retry,
        .on_done = tui_on_done,
        .on_tool_output_chunk = tui_on_tool_output_chunk,
        .on_approval_request = tui_on_approval_request,
        .on_file_diff = tui_on_file_diff,
        .on_plan_update = tui_on_plan_update,
        .on_user_input_request = tui_on_user_input_request,
        .on_steer_poll = tui_on_steer_poll,
        .on_compact = tui_on_compact,
    };

    ai_runtime_status_t status = ai_runtime_execute_stream(NULL, &rctx, &cbs, app);

    pthread_mutex_lock(&app->state_lock);
    if (app->turn_had_patch_success) {
        pico_undo_mark_mutation(&app->undo_stack);
    }
    pico_undo_commit_turn(&app->undo_stack);
    app->turn_had_patch_success = false;
    if (app->restore_sandbox_after_turn) {
        app->sandbox = app->saved_sandbox_before_turn;
        app->restore_sandbox_after_turn = false;
    }
    if (app->active_asst_acc.data && app->active_asst_acc.len > 0) {
        csilk_json_t* amsg = csilk_json_object();
        csilk_json_add_string(amsg, "role", "assistant");
        csilk_json_add_string(amsg, "content", app->active_asst_acc.data);
        csilk_json_array_append(app->history, amsg);
    } else if (status.code != AI_RUNTIME_ERR_OK) {
        tui_pop_trailing_user_locked(app);
    }
    tui_save_session_locked(app);
    bool    was_cancelled = (status.code == AI_RUNTIME_ERR_CANCELLED || app->turn_cancel);
    if (status.code == AI_RUNTIME_ERR_OK) {
        app->last_turn_failed = false;
        sb_clear(&app->last_failed_prompt);
        sb_clear(&app->last_failed_display_prompt);
        app->last_failed_image_count = 0;
        if (strcmp(rctx.stats.finish_reason, "budget") == 0) {
            char bmsg[256];
            snprintf(bmsg,
                     sizeof(bmsg),
                     "Turn limit reached (%d/%d). Send 'continue' to keep going, or adjust max_turns (--max-turns N / pico-agent config set max_turns N).",
                     rctx.stats.iterations_done,
                     rctx.limits.max_iterations);
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", bmsg);
        } else if (app->plan_mode) {
            tui_add_entry_locked(app,
                                 ENTRY_SYSTEM,
                                 "",
                                 "Plan ready — press Shift+Tab or /mode edit to execute.");
        }
    } else if (!was_cancelled) {
        app->last_turn_failed = true;
        sb_clear(&app->last_failed_prompt);
        if (prompt_for_retry && prompt_for_retry[0]) {
            sb_append(&app->last_failed_prompt, prompt_for_retry);
        }
        sb_clear(&app->last_failed_display_prompt);
        if (app->active_display_prompt.data && app->active_display_prompt.len > 0) {
            sb_append_n(&app->last_failed_display_prompt,
                        app->active_display_prompt.data,
                        app->active_display_prompt.len);
        }
        app->last_failed_image_count = img_cnt;
        for (size_t ii = 0; ii < img_cnt && ii < AI_VISION_MAX_IMAGES; ii++) {
            memcpy(app->last_failed_images[ii], img_copies[ii], PATH_MAX);
            app->last_failed_images[ii][PATH_MAX - 1] = '\0';
        }
        app->last_failed_history_len = pre_turn_hist_len;
        if (strstr(status.detail, "Max turns reached") != NULL ||
            strstr(status.message, "Max iterations") != NULL) {
            tui_add_entry_locked(
                app,
                ENTRY_SYSTEM,
                "",
                "Turn limit reached without a final summary. Send 'continue' or raise max_turns (--max-turns N / pico-agent config set max_turns N).");
        } else {
            tui_add_entry_locked(
                app, ENTRY_SYSTEM, "", "Model call failed. Type /retry (or press Alt+R) to retry.");
        }
    }
    free(prompt_for_retry);
    int64_t dur_ms = (app->turn_started_ms > 0) ? (tui_monotonic_ms() - app->turn_started_ms) : 0;
    bool    do_bell = (app->enable_bell && dur_ms >= 5000);
    char    notify_copy[512];
    char    sid_copy[64];
    char    last_msg_copy[513] = {0};
    int     last_tok_copy = app->last_tokens;
    snprintf(notify_copy, sizeof(notify_copy), "%s", app->notify_cmd);
    snprintf(sid_copy, sizeof(sid_copy), "%s", app->session_id);
    if (app->active_asst_acc.data && app->active_asst_acc.len > 0) {
        size_t take = app->active_asst_acc.len < 512 ? app->active_asst_acc.len : 512;
        memcpy(last_msg_copy, app->active_asst_acc.data, take);
        last_msg_copy[take] = '\0';
    }
    app->last_turn_was_cancelled = was_cancelled;
    app->turn_running = false;
    app->shell_mode = false;
    app->approval_pending = false;
    app->has_active_asst = false;
    app->has_active_think = false;
    app->active_plan_summary[0] = '\0';
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);

    if (do_bell) {
        ssize_t ignored_b = write(STDOUT_FILENO, "\x07", 1);
        (void)ignored_b;
    }
    coding_hooks_run_stop(ws_copy,
                          sid_copy,
                          was_cancelled ? "cancelled" : (status.code == AI_RUNTIME_ERR_OK ? "ok" : "error"),
                          last_tok_copy,
                          last_msg_copy);
    if (notify_copy[0]) {
        pico_cli_fire_notify(notify_copy,
                             sid_copy,
                             ws_copy,
                             was_cancelled ? "cancelled" : (status.code == AI_RUNTIME_ERR_OK ? "ok" : "error"),
                             last_tok_copy,
                             last_msg_copy,
                             false);
    }

    ai_runtime_context_free(&rctx);
    tui_refresh_git_summary(app);
    tui_wake(app);
    return NULL;
}

static void
tui_shell_chunk_cb(const char* stream, const char* chunk, void* udata)
{
    (void)stream;
    tui_app_t* app = (tui_app_t*)udata;
    if (!chunk || !chunk[0]) {
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    if (app->active_shell_entry_idx < app->entry_count) {
        tui_entry_t* e = &app->entries[app->active_shell_entry_idx];
        if (e->output.len < TUI_TOOL_OUT_LIMIT) {
            size_t rem = TUI_TOOL_OUT_LIMIT - e->output.len;
            size_t clen = strlen(chunk);
            sb_append_n(&e->output, chunk, clen < rem ? clen : rem);
        }
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static void*
tui_shell_worker(void* arg)
{
    tui_app_t* app = (tui_app_t*)arg;
    char       ws_copy[PATH_MAX];
    char*      cmd = NULL;
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    cmd = strdup(app->active_shell_cmd.data ? app->active_shell_cmd.data : "");
    pthread_mutex_unlock(&app->state_lock);

    coding_shell_result_t sres;
    coding_shell_run(ws_copy,
                     NULL,
                     cmd ? cmd : "",
                     AI_SANDBOX_DANGER_FULL_ACCESS,
                     true,
                     60000,
                     &app->turn_cancel,
                     tui_shell_chunk_cb,
                     app,
                     &sres);
    free(cmd);

    pthread_mutex_lock(&app->state_lock);
    if (app->active_shell_entry_idx < app->entry_count) {
        tui_entry_t* e = &app->entries[app->active_shell_entry_idx];
        e->done = true;
        e->is_err = (sres.exit_code != 0 || sres.timed_out || sres.cancelled);
        if (e->started_ms > 0) {
            e->elapsed_ms = tui_monotonic_ms() - e->started_ms;
            if (e->elapsed_ms < 0) {
                e->elapsed_ms = 0;
            }
        }
        sb_clear(&e->text);
        sb_printf(&e->text,
                  "exit %d%s%s",
                  sres.exit_code,
                  sres.timed_out ? " (timed out)" : "",
                  sres.cancelled ? " (cancelled)" : "");
    }
    app->turn_running = false;
    app->shell_mode = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);

    coding_shell_result_free(&sres);
    tui_refresh_git_summary(app);
    tui_wake(app);
    return NULL;
}

static void
tui_join_previous_worker(tui_app_t* app)
{
    pthread_mutex_lock(&app->state_lock);
    bool need_join = (!app->turn_running && app->turn_thread_valid);
    pthread_mutex_unlock(&app->state_lock);
    if (need_join) {
        pthread_join(app->turn_thread, NULL);
        pthread_mutex_lock(&app->state_lock);
        app->turn_thread_valid = false;
        pthread_mutex_unlock(&app->state_lock);
    }
}

static void*
tui_compact_worker(void* arg)
{
    tui_app_t*    app = (tui_app_t*)arg;
    char          focus[512] = {0};
    char          prov[64] = {0};
    char          mod[128] = {0};
    char          ws[PATH_MAX] = {0};
    char          sid[64] = {0};
    char          plan_json[4096] = {0};
    char          touched[2048] = {0};
    int           cfg_cw = 0;
    int           last_pt = 0;
    csilk_json_t* hcopy = NULL;

    pthread_mutex_lock(&app->state_lock);
    snprintf(focus, sizeof(focus), "%s", app->compact_focus);
    snprintf(prov, sizeof(prov), "%s", app->provider);
    snprintf(mod, sizeof(mod), "%s", app->model);
    snprintf(ws, sizeof(ws), "%s", app->workspace_root);
    snprintf(sid, sizeof(sid), "%s", app->session_id);
    snprintf(plan_json, sizeof(plan_json), "%s", app->active_plan_json);
    pico_undo_format_touched_files(&app->undo_stack, touched, sizeof(touched));
    cfg_cw = app->context_window;
    last_pt = app->last_prompt_tokens;
    if (app->history) {
        hcopy = csilk_json_copy(app->history);
        if (!hcopy) {
            size_t hl = 0;
            char*  hs = csilk_json_serialize(app->history, &hl);
            if (hs) {
                hcopy = csilk_json_parse(hs);
                free(hs);
            }
        }
    }
    pthread_mutex_unlock(&app->state_lock);

    coding_compact_options_t copts;
    coding_compact_options_init(&copts);
    copts.trigger = CODING_COMPACT_TRIGGER_MANUAL;
    copts.focus = focus[0] ? focus : NULL;
    copts.provider = prov;
    copts.model = mod;
    copts.workspace_root = ws;
    copts.session_id = sid;
    copts.active_plan_json = plan_json;
    copts.modified_files_summary = touched;
    copts.context_window = cfg_cw;
    copts.keep_min_messages = 4;
    copts.allow_llm = true;
    copts.run_hooks = true;
    copts.cancel_token = &app->turn_cancel;

    coding_compact_result_t cres;
    memset(&cres, 0, sizeof(cres));
    int rc = hcopy ? coding_compact_history(&hcopy, &copts, &cres) : -1;

    pthread_mutex_lock(&app->state_lock);
    bool cancelled = app->turn_cancel;
    if (cancelled) {
        csilk_json_free(hcopy);
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Compaction cancelled.");
    } else if (rc == 0 && cres.compacted && hcopy) {
        csilk_json_free(app->history);
        app->history = hcopy;
        app->compact_count++;
        app->last_prompt_tokens = 0;
        app->has_active_asst = false;
        app->has_active_think = false;
        tui_save_session_locked(app);
        tui_add_compact_entry_locked(app,
                                     cres.trigger_name,
                                     cres.strategy_name,
                                     cres.messages_compacted,
                                     cres.tokens_before,
                                     cres.tokens_after,
                                     cres.summary);
        app->scroll_offset = 0;
    } else if (cres.blocked_by_hook) {
        csilk_json_free(hcopy);
        char bmsg[320];
        snprintf(bmsg, sizeof(bmsg), "Compaction blocked by PreCompact hook: %s", cres.block_reason);
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", bmsg);
    } else if (rc == 0) {
        csilk_json_free(hcopy);
        char nmsg[160];
        snprintf(nmsg,
                 sizeof(nmsg),
                 "Nothing to compact yet (%zu messages, ~%zu est. tokens).",
                 cres.messages_before,
                 coding_compact_effective_context_tokens(cres.tokens_before, last_pt));
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", nmsg);
    } else {
        csilk_json_free(hcopy);
        tui_add_entry_locked(app, ENTRY_ERROR, "Error", "Compaction failed.");
    }
    coding_compact_result_free(&cres);
    app->turn_running = false;
    app->compact_mode = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
    return NULL;
}

static void
tui_start_turn(tui_app_t* app, const char* prompt)
{
    tui_join_previous_worker(app);
    pthread_mutex_lock(&app->state_lock);
    if (app->turn_running) {
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    sb_clear(&app->active_prompt);
    sb_append(&app->active_prompt, prompt);
    sb_clear(&app->active_display_prompt);
    sb_append(&app->active_display_prompt, prompt);
    tui_add_entry_locked(app, ENTRY_USER, "You", prompt);
    app->scroll_offset = 0;
    app->turn_cancel = false;
    app->turn_running = true;
    app->shell_mode = false;
    app->compact_mode = false;
    app->turn_start_sec = time(NULL);
    app->turn_started_ms = tui_monotonic_ms();
    snprintf(app->active_status_text, sizeof(app->active_status_text), "Working");
    if (pthread_create(&app->turn_thread, NULL, tui_turn_worker, app) == 0) {
        app->turn_thread_valid = true;
    } else {
        app->turn_running = false;
        tui_add_entry_locked(app, ENTRY_ERROR, "Error", "Failed to spawn agent worker thread");
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static bool tui_is_running(tui_app_t* app);

static void
tui_retry_last_failed_turn(tui_app_t* app)
{
    if (tui_is_running(app)) {
        tui_add_system_msg(app, "Cannot /retry while a task is running.");
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    if (!app->last_turn_failed || !app->last_failed_prompt.data || app->last_failed_prompt.len == 0) {
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, "No failed turn to retry.");
        return;
    }
    if (app->history && csilk_json_array_size(app->history) > app->last_failed_history_len) {
        csilk_json_t* trimmed = csilk_json_array();
        for (size_t i = 0; i < app->last_failed_history_len; i++) {
            csilk_json_t* item = csilk_json_array_get(app->history, i);
            if (item) {
                csilk_json_array_append(trimmed, csilk_json_copy(item));
            }
        }
        csilk_json_free(app->history);
        app->history = trimmed;
    }
    if (app->pending_image_count == 0 && app->last_failed_image_count > 0) {
        app->pending_image_count = app->last_failed_image_count;
        for (size_t ii = 0; ii < app->last_failed_image_count && ii < AI_VISION_MAX_IMAGES; ii++) {
            memcpy(app->pending_images[ii], app->last_failed_images[ii], PATH_MAX);
            app->pending_images[ii][PATH_MAX - 1] = '\0';
        }
    }
    char* retry_prompt = strdup(app->last_failed_prompt.data);
    app->last_turn_failed = false;
    pthread_mutex_unlock(&app->state_lock);
    if (retry_prompt) {
        tui_start_turn(app, retry_prompt);
        free(retry_prompt);
    }
}

static void
tui_start_shell(tui_app_t* app, const char* cmd)
{
    tui_join_previous_worker(app);
    pthread_mutex_lock(&app->state_lock);
    if (app->turn_running) {
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Wait for current task to finish or press Ctrl+C.");
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    sb_clear(&app->active_shell_cmd);
    sb_append(&app->active_shell_cmd, cmd);
    size_t idx = tui_add_entry_locked(app, ENTRY_TOOL, "!shell", "");
    snprintf(app->entries[idx].args, sizeof(app->entries[idx].args), "$ %s", cmd);
    app->entries[idx].done = false;
    app->entries[idx].started_ms = tui_monotonic_ms();
    app->entries[idx].elapsed_ms = -1;
    app->active_shell_entry_idx = idx;
    app->scroll_offset = 0;
    app->turn_cancel = false;
    app->turn_running = true;
    app->shell_mode = true;
    app->turn_start_sec = time(NULL);
    snprintf(app->active_status_text, sizeof(app->active_status_text), "Running shell: %.60s", cmd);
    if (pthread_create(&app->turn_thread, NULL, tui_shell_worker, app) == 0) {
        app->turn_thread_valid = true;
    } else {
        app->turn_running = false;
        app->shell_mode = false;
        app->entries[idx].done = true;
        app->entries[idx].is_err = true;
        sb_append(&app->entries[idx].text, "failed to spawn shell thread");
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

/* -------------------------------------------------------------------------- */
/* Slash commands & history                                                   */
/* -------------------------------------------------------------------------- */

static void
tui_push_history(tui_app_t* app, const char* line)
{
    if (!line || !line[0]) {
        return;
    }
    if (app->hist_count > 0 && strcmp(app->input_hist[app->hist_count - 1], line) == 0) {
        return;
    }
    if (app->hist_count >= TUI_MAX_INPUT_HIST) {
        free(app->input_hist[0]);
        memmove(&app->input_hist[0],
                &app->input_hist[1],
                (size_t)(TUI_MAX_INPUT_HIST - 1) * sizeof(char*));
        app->hist_count--;
    }
    app->input_hist[app->hist_count++] = strdup(line);
    if (!app->history_disabled) {
        (void)pico_cli_history_append(line);
    }
}

static bool
tui_is_running(tui_app_t* app)
{
    pthread_mutex_lock(&app->state_lock);
    bool r = app->turn_running;
    pthread_mutex_unlock(&app->state_lock);
    return r;
}

static bool
shell_escape_single_quoted(const char* src, char* out, size_t cap)
{
    if (!src || !out || cap < 3) {
        return false;
    }
    size_t pos = 0;
    out[pos++] = '\'';
    for (const char* p = src; *p; p++) {
        if (*p == '\'') {
            if (pos + 4 >= cap) {
                return false;
            }
            memcpy(out + pos, "'\\''", 4);
            pos += 4;
        } else {
            if (pos + 1 >= cap) {
                return false;
            }
            out[pos++] = *p;
        }
    }
    if (pos + 2 > cap) {
        return false;
    }
    out[pos++] = '\'';
    out[pos] = '\0';
    return true;
}

static bool
parse_sandbox_strict(const char* s, ai_sandbox_mode_t* out)
{
    if (!s || !out) {
        return false;
    }
    if (strcmp(s, "read-only") == 0) {
        *out = AI_SANDBOX_READ_ONLY;
        return true;
    }
    if (strcmp(s, "workspace-write") == 0) {
        *out = AI_SANDBOX_WORKSPACE_WRITE;
        return true;
    }
    if (strcmp(s, "danger-full-access") == 0) {
        *out = AI_SANDBOX_DANGER_FULL_ACCESS;
        return true;
    }
    return false;
}

static bool
parse_approval_strict(const char* s, ai_approval_policy_t* out)
{
    if (!s || !out) {
        return false;
    }
    if (strcmp(s, "untrusted") == 0) {
        *out = AI_APPROVAL_UNTRUSTED;
        return true;
    }
    if (strcmp(s, "on-request") == 0) {
        *out = AI_APPROVAL_ON_REQUEST;
        return true;
    }
    if (strcmp(s, "on-failure") == 0) {
        *out = AI_APPROVAL_ON_FAILURE;
        return true;
    }
    if (strcmp(s, "never") == 0) {
        *out = AI_APPROVAL_NEVER;
        return true;
    }
    return false;
}

static bool
ci_contains(const char* hay, const char* needle)
{
    if (!needle || !needle[0]) {
        return true;
    }
    if (!hay || !hay[0]) {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char* p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static void
tui_modal_close(tui_app_t* app)
{
    app->modal_kind = MODAL_NONE;
    app->modal_title[0] = '\0';
    app->modal_filterable = false;
    app->modal_sel = 0;
    app->modal_scroll = 0;
    app->modal_count = 0;
    sb_clear(&app->modal_filter);
    app->dirty = true;
}

static void
tui_modal_push(tui_app_t* app, const char* label, const char* desc, const char* value, const char* extra, bool active)
{
    if (app->modal_count >= app->modal_cap) {
        size_t            ncap = (app->modal_cap == 0) ? 16 : app->modal_cap * 2;
        tui_modal_item_t* ni = (tui_modal_item_t*)realloc(app->modal_items, ncap * sizeof(tui_modal_item_t));
        if (!ni) {
            return;
        }
        app->modal_items = ni;
        app->modal_cap = ncap;
    }
    tui_modal_item_t* it = &app->modal_items[app->modal_count++];
    memset(it, 0, sizeof(*it));
    snprintf(it->label, sizeof(it->label), "%.159s", label ? label : "");
    snprintf(it->desc, sizeof(it->desc), "%.199s", desc ? desc : "");
    snprintf(it->value, sizeof(it->value), "%.255s", value ? value : "");
    snprintf(it->extra, sizeof(it->extra), "%.63s", extra ? extra : "");
    it->active = active;
}

static int
tui_modal_filtered_indices(const tui_app_t* app, int* out_idx, int max_out)
{
    const char* f = (app->modal_filterable && app->modal_filter.data) ? app->modal_filter.data : "";
    int         cnt = 0;
    for (size_t i = 0; i < app->modal_count && cnt < max_out; i++) {
        const tui_modal_item_t* it = &app->modal_items[i];
        if (!f[0] || ci_contains(it->label, f) || ci_contains(it->desc, f) || ci_contains(it->value, f)) {
            out_idx[cnt++] = (int)i;
        }
    }
    return cnt;
}

static void
tui_modal_open_models(tui_app_t* app)
{
    tui_modal_close(app);
    app->modal_kind = MODAL_MODEL;
    app->modal_filterable = true;
    snprintf(app->modal_title, sizeof(app->modal_title), "Select Model (providers)");

    ai_config_t* cfg = ai_config_acquire();
    if (cfg && cfg->provider_count > 0) {
        const char* cur_p = app->provider[0] ? app->provider : cfg->default_provider;
        const char* cur_m = app->model[0] ? app->model : cfg->default_model;
        for (int i = 0; i < cfg->provider_count; i++) {
            const ai_provider_t* p = &cfg->providers[i];
            const char*          drv = ai_provider_resolve_driver(p);
            for (int j = 0; j < p->model_count; j++) {
                const char* m = p->models[j];
                if (!m || !m[0]) {
                    continue;
                }
                char lbl[160];
                snprintf(lbl, sizeof(lbl), "%s/%s", p->id, m);
                bool active = (cur_p && strcmp(p->id, cur_p) == 0 && cur_m && strcmp(m, cur_m) == 0);
                tui_modal_push(app, lbl, drv, m, p->id, active);
                if (active) {
                    app->modal_sel = (int)app->modal_count - 1;
                }
            }
        }
    }
    if (cfg) {
        ai_config_release(cfg);
    }
    if (app->modal_count == 0) {
        tui_modal_close(app);
        tui_add_system_msg(app, "No AI providers/models configured.");
        return;
    }
    app->dirty = true;
}

static void
format_rel_age(int64_t ts, char* out, size_t cap)
{
    int64_t now = (int64_t)time(NULL);
    int64_t d = (ts > 0 && now >= ts) ? (now - ts) : 0;
    if (d < 60) {
        snprintf(out, cap, "%llds ago", (long long)d);
    } else if (d < 3600) {
        snprintf(out, cap, "%lldm ago", (long long)(d / 60));
    } else if (d < 86400) {
        snprintf(out, cap, "%lldh ago", (long long)(d / 3600));
    } else {
        snprintf(out, cap, "%lldd ago", (long long)(d / 86400));
    }
}

static void
tui_modal_open_resume(tui_app_t* app)
{
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);

    pico_cli_session_meta_t items[24];
    int                     cnt = pico_cli_session_list(ws_copy, items, 24);
    if (cnt == 0) {
        tui_add_system_msg(app, "No saved sessions found.");
        return;
    }
    tui_modal_close(app);
    app->modal_kind = MODAL_RESUME;
    app->modal_filterable = true;
    snprintf(app->modal_title, sizeof(app->modal_title), "Resume Session");
    for (int i = 0; i < cnt; i++) {
        char age[32];
        char desc[200];
        format_rel_age(items[i].updated_at, age, sizeof(age));
        snprintf(desc,
                 sizeof(desc),
                 "%s · %d msgs · %d tok · %s",
                 age,
                 items[i].message_count,
                 items[i].total_tokens,
                 items[i].title[0] ? items[i].title : "(untitled)");
        bool active = (strcmp(items[i].id, app->session_id) == 0);
        tui_modal_push(app, items[i].id, desc, items[i].id, "", active);
    }
    app->dirty = true;
}

static void
tui_modal_open_approvals(tui_app_t* app)
{
    tui_modal_close(app);
    app->modal_kind = MODAL_APPROVALS;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Approval & Sandbox Preset");
    tui_modal_push(app,
                   "PLAN (Read-only)",
                   "sandbox=read-only, approval=on-request",
                   "plan",
                   "",
                   app->sandbox == AI_SANDBOX_READ_ONLY);
    tui_modal_push(app,
                   "EDIT (Ask on write/shell)",
                   "sandbox=workspace-write, approval=on-request",
                   "edit",
                   "",
                   app->sandbox == AI_SANDBOX_WORKSPACE_WRITE && app->approval == AI_APPROVAL_ON_REQUEST);
    tui_modal_push(app,
                   "AUTO (Workspace full auto)",
                   "sandbox=workspace-write, approval=never",
                   "auto",
                   "",
                   app->sandbox == AI_SANDBOX_WORKSPACE_WRITE && app->approval == AI_APPROVAL_NEVER);
    tui_modal_push(app,
                   "FULL ACCESS (Unrestricted)",
                   "sandbox=danger-full-access, approval=never",
                   "danger",
                   "",
                   app->sandbox == AI_SANDBOX_DANGER_FULL_ACCESS);
    for (size_t i = 0; i < app->modal_count; i++) {
        if (app->modal_items[i].active) {
            app->modal_sel = (int)i;
            break;
        }
    }
    app->dirty = true;
}

static void
tui_modal_open_effort(tui_app_t* app)
{
    tui_modal_close(app);
    app->modal_kind = MODAL_EFFORT;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Reasoning Effort");
    const char* cur = app->reasoning_effort[0] ? app->reasoning_effort : "auto";
    tui_modal_push(app, "auto", "Provider default reasoning effort", "auto", "", strcmp(cur, "auto") == 0);
    tui_modal_push(app, "low", "Faster responses, lighter reasoning", "low", "", strcmp(cur, "low") == 0);
    tui_modal_push(app, "medium", "Balanced speed and reasoning depth", "medium", "", strcmp(cur, "medium") == 0);
    tui_modal_push(app, "high", "Maximum reasoning depth for hard tasks", "high", "", strcmp(cur, "high") == 0);
    for (size_t i = 0; i < app->modal_count; i++) {
        if (app->modal_items[i].active) {
            app->modal_sel = (int)i;
            break;
        }
    }
    app->dirty = true;
}

static void
tui_modal_open_hist_search(tui_app_t* app)
{
    if (app->hist_count == 0) {
        tui_add_system_msg(app, "No history entries yet.");
        return;
    }
    tui_modal_close(app);
    app->modal_kind = MODAL_HIST_SEARCH;
    app->modal_filterable = true;
    snprintf(app->modal_title, sizeof(app->modal_title), "Search History (Ctrl+R)");
    for (int i = app->hist_count - 1; i >= 0; i--) {
        const char* entry = app->input_hist[i];
        if (!entry || !entry[0]) {
            continue;
        }
        bool dup = false;
        for (size_t j = 0; j < app->modal_count; j++) {
            if (strcmp(app->modal_items[j].value, entry) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        char one_line[160];
        size_t pos = 0;
        for (const char* p = entry; *p && pos + 1 < sizeof(one_line); p++) {
            one_line[pos++] = (*p == '\n' || *p == '\r') ? ' ' : *p;
        }
        one_line[pos] = '\0';
        tui_modal_push(app, one_line, "", entry, "", false);
    }
    app->dirty = true;
}

static void
tui_modal_open_skills(tui_app_t* app)
{
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);

    coding_skill_meta_t items[64];
    size_t              cnt = coding_skills_discover(ws_copy, items, 64);
    if (cnt == 0) {
        tui_add_system_msg(app, "No local SKILL.md entries found (add .agents/skills/<name>/SKILL.md).");
        return;
    }
    tui_modal_close(app);
    app->modal_kind = MODAL_SKILLS;
    app->modal_filterable = true;
    snprintf(app->modal_title, sizeof(app->modal_title), "Local Skills (Enter to insert $skill)");
    for (size_t i = 0; i < cnt; i++) {
        char desc[200];
        snprintf(desc,
                 sizeof(desc),
                 "[%.24s] %.160s",
                 items[i].source,
                 items[i].description[0] ? items[i].description : "Local SKILL.md");
        tui_modal_push(app, items[i].name, desc, items[i].name, items[i].source, false);
    }
    app->dirty = true;
}

static void
tui_modal_open_mcp(tui_app_t* app)
{
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);

    coding_local_mcp_server_info_t items[32];
    size_t                         cnt = coding_local_mcp_list_servers(ws_copy, items, 32);
    if (cnt == 0) {
        tui_add_system_msg(app, "No local MCP servers configured (use `pico-agent mcp add ...`).");
        return;
    }
    tui_modal_close(app);
    app->modal_kind = MODAL_MCP;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Local MCP Servers (Space/e toggle, Enter/t test)");
    for (size_t i = 0; i < cnt; i++) {
        char tool_preview[96] = {0};
        if (items[i].enabled) {
            char tnames[4][128];
            size_t tcnt = coding_local_mcp_list_server_tools(ws_copy, items[i].name, tnames, 4);
            if (tcnt > 0) {
                size_t pos = (size_t)snprintf(tool_preview, sizeof(tool_preview), " · tools:");
                for (size_t k = 0; k < tcnt && k < 3 && pos + 2 < sizeof(tool_preview); k++) {
                    pos += (size_t)snprintf(tool_preview + pos,
                                            sizeof(tool_preview) - pos,
                                            "%s%.20s",
                                            k == 0 ? " " : ",",
                                            tnames[k]);
                }
            }
        }
        char desc[200];
        snprintf(desc,
                 sizeof(desc),
                 "[%s] [%.12s] %.90s%.60s",
                 items[i].enabled ? "ON" : "OFF",
                 items[i].transport,
                 items[i].target,
                 tool_preview);
        tui_modal_push(app, items[i].name, desc, items[i].name, items[i].transport, items[i].enabled);
    }
    app->dirty = true;
}

static void
tui_modal_open_personality(tui_app_t* app)
{
    char cur[24] = {0};
    pthread_mutex_lock(&app->state_lock);
    snprintf(cur, sizeof(cur), "%s", app->personality[0] ? app->personality : "pragmatic");
    pthread_mutex_unlock(&app->state_lock);
    tui_modal_close(app);
    app->modal_kind = MODAL_PERSONALITY;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Communication Personality (Enter to apply)");
    tui_modal_push(app,
                   "pragmatic",
                   "Direct, concise engineering focus (default)",
                   "pragmatic",
                   "",
                   strcmp(cur, "pragmatic") == 0);
    tui_modal_push(app,
                   "friendly",
                   "Warm, collaborative explanations alongside edits",
                   "friendly",
                   "",
                   strcmp(cur, "friendly") == 0);
    tui_modal_push(app,
                   "terse",
                   "Minimal prose, code-first findings & diffs",
                   "terse",
                   "",
                   strcmp(cur, "terse") == 0);
    app->dirty = true;
}

static void
tui_on_subagent_event(const char*                   event_type,
                      const coding_subagent_info_t* info,
                      const char*                   detail,
                      void*                         udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    if (!app || !event_type || !info) {
        return;
    }
    if (strcmp(event_type, "tool_call") == 0 || strcmp(event_type, "started") == 0 ||
        strcmp(event_type, "completed") == 0 || strcmp(event_type, "failed") == 0 ||
        strcmp(event_type, "cancelled") == 0 || strcmp(event_type, "steered") == 0) {
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(event_type, "tool_call") == 0) {
            snprintf(app->active_status_text,
                     sizeof(app->active_status_text),
                     "subagent %s/%s -> %s",
                     info->agent_id,
                     info->role,
                     detail && detail[0] ? detail : "tool");
        } else {
            snprintf(app->active_status_text,
                     sizeof(app->active_status_text),
                     "subagent %s/%s %s",
                     info->agent_id,
                     info->role,
                     event_type);
        }
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        tui_wake(app);
    }
}

static void
tui_modal_fill_features(tui_app_t* app, int keep_sel)
{
    bool f_ws = false, f_ac = false, f_bl = false, f_th = false, f_ms = false, f_sa = true;
    pthread_mutex_lock(&app->state_lock);
    f_ws = app->enable_web_search;
    f_ac = (app->auto_compact_pct >= 0);
    f_bl = app->enable_bell;
    f_th = app->enable_thinking;
    f_ms = app->mouse_scroll_enabled;
    f_sa = app->enable_subagents;
    pthread_mutex_unlock(&app->state_lock);
    bool f_hk = coding_hooks_is_enabled();
    bool f_mp = coding_local_mcp_is_pool_enabled();

    app->modal_count = 0;
    app->modal_kind = MODAL_FEATURES;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Feature Flags (Space/Enter toggle, Esc close)");

    tui_modal_push(app,
                   f_ws ? "[x] web_search" : "[ ] web_search",
                   "Enable web_search & fetch_webpage tools",
                   "web_search",
                   "",
                   f_ws);
    tui_modal_push(app,
                   f_hk ? "[x] hooks" : "[ ] hooks",
                   "Run PreToolUse/PostToolUse/Stop lifecycle hooks",
                   "hooks",
                   "",
                   f_hk);
    tui_modal_push(app,
                   f_mp ? "[x] mcp_pool" : "[ ] mcp_pool",
                   "Reuse persistent stdio MCP subprocesses",
                   "mcp_pool",
                   "",
                   f_mp);
    tui_modal_push(app,
                   f_ac ? "[x] auto_compact" : "[ ] auto_compact",
                   "Auto-compact history near context threshold",
                   "auto_compact",
                   "",
                   f_ac);
    tui_modal_push(app,
                   f_bl ? "[x] bell" : "[ ] bell",
                   "Ring terminal bell on turn completion",
                   "bell",
                   "",
                   f_bl);
    tui_modal_push(app,
                   f_th ? "[x] thinking" : "[ ] thinking",
                   "Enable reasoning/thinking output by default",
                   "thinking",
                   "",
                   f_th);
    tui_modal_push(app,
                   f_sa ? "[x] subagents" : "[ ] subagents",
                   "Enable delegate_task & async subagent tools",
                   "subagents",
                   "",
                   f_sa);
    tui_modal_push(app,
                   f_ms ? "[x] mouse_scroll" : "[ ] mouse_scroll",
                   "Mouse wheel scrolling (Alt+M to toggle for drag select)",
                   "mouse_scroll",
                   "",
                   f_ms);
    if (keep_sel >= 0 && (size_t)keep_sel < app->modal_count) {
        app->modal_sel = keep_sel;
    } else {
        app->modal_sel = 0;
    }
    app->dirty = true;
}

static void
tui_modal_open_theme(tui_app_t* app)
{
    app->modal_count = 0;
    app->modal_kind = MODAL_THEME;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Select Theme (Enter apply, Esc close)");
    tui_modal_push(app, "codex", "Default cyan/green Codex styling", "codex", "", strcmp(app->theme, "codex") == 0);
    tui_modal_push(app, "nord", "Cool blue Nord palette", "nord", "", strcmp(app->theme, "nord") == 0);
    tui_modal_push(app, "mono", "Monochrome high-contrast (NO_COLOR friendly)", "mono", "", strcmp(app->theme, "mono") == 0);
    app->modal_sel = 0;
    app->modal_scroll = 0;
    app->dirty = true;
}

static void
tui_modal_open_statusline(tui_app_t* app)
{
    app->modal_count = 0;
    app->modal_kind = MODAL_STATUSLINE;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Statusline Segments (Space/Enter toggle, Esc close)");
    tui_modal_push(app, app->status_show_git ? "[x] git" : "[ ] git", "Show git branch and dirty count in header", "git", "", app->status_show_git);
    tui_modal_push(app, app->status_show_tokens ? "[x] tokens" : "[ ] tokens", "Show tool/token/cost stats in footer", "tokens", "", app->status_show_tokens);
    tui_modal_push(app, app->status_show_effort ? "[x] effort" : "[ ] effort", "Show reasoning effort tag in header", "effort", "", app->status_show_effort);
    app->modal_sel = 0;
    app->modal_scroll = 0;
    app->dirty = true;
}

static void
tui_modal_open_find(tui_app_t* app)
{
    app->modal_count = 0;
    app->modal_kind = MODAL_FIND;
    app->modal_filterable = true;
    sb_clear(&app->modal_filter);
    snprintf(app->modal_title, sizeof(app->modal_title), "Search Transcript (type to filter, Esc close)");
    pthread_mutex_lock(&app->state_lock);
    for (size_t i = app->entry_count; i > 0 && app->modal_count < 120; i--) {
        const tui_entry_t* e = &app->entries[i - 1];
        if (!e->text.data || !e->text.data[0]) {
            continue;
        }
        char preview[180];
        size_t plen = e->text.len < 160 ? e->text.len : 160;
        size_t p = 0;
        for (size_t k = 0; k < plen && p + 1 < sizeof(preview); k++) {
            char c = e->text.data[k];
            preview[p++] = (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
        }
        preview[p] = '\0';
        char val[32];
        snprintf(val, sizeof(val), "%zu", i - 1);
        tui_modal_push(app, e->title[0] ? e->title : "entry", preview, val, "", false);
    }
    pthread_mutex_unlock(&app->state_lock);
    app->modal_sel = 0;
    app->modal_scroll = 0;
    app->dirty = true;
}

static const char*
tui_accent_color(const tui_app_t* app)
{
    if (!app) {
        return ANSI_CYAN;
    }
    if (strcmp(app->theme, "nord") == 0) {
        return ANSI_BLUE;
    }
    if (strcmp(app->theme, "mono") == 0) {
        return ANSI_BOLD;
    }
    return ANSI_CYAN;
}

static void
tui_modal_open_features(tui_app_t* app)
{
    tui_modal_close(app);
    tui_modal_fill_features(app, 0);
}

static void
tui_toggle_feature_item(tui_app_t* app, const char* feat, int keep_sel)
{
    bool next_val = false;
    if (strcmp(feat, "web_search") == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->enable_web_search = !app->enable_web_search;
        next_val = app->enable_web_search;
        pthread_mutex_unlock(&app->state_lock);
    } else if (strcmp(feat, "hooks") == 0) {
        next_val = !coding_hooks_is_enabled();
        coding_hooks_set_enabled(next_val);
    } else if (strcmp(feat, "mcp_pool") == 0) {
        next_val = !coding_local_mcp_is_pool_enabled();
        coding_local_mcp_set_pool_enabled(next_val);
    } else if (strcmp(feat, "auto_compact") == 0) {
        pthread_mutex_lock(&app->state_lock);
        next_val = (app->auto_compact_pct < 0);
        app->auto_compact_pct = next_val ? 80 : -1;
        pthread_mutex_unlock(&app->state_lock);
    } else if (strcmp(feat, "bell") == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->enable_bell = !app->enable_bell;
        next_val = app->enable_bell;
        pthread_mutex_unlock(&app->state_lock);
    } else if (strcmp(feat, "thinking") == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->enable_thinking = !app->enable_thinking;
        app->show_thinking = app->enable_thinking;
        next_val = app->enable_thinking;
        pthread_mutex_unlock(&app->state_lock);
    } else if (strcmp(feat, "subagents") == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->enable_subagents = !app->enable_subagents;
        next_val = app->enable_subagents;
        pthread_mutex_unlock(&app->state_lock);
    } else if (strcmp(feat, "mouse_scroll") == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->mouse_scroll_enabled = !app->mouse_scroll_enabled;
        next_val = app->mouse_scroll_enabled;
        pthread_mutex_unlock(&app->state_lock);
        tui_apply_mouse_scroll_seq(next_val);
        tui_modal_fill_features(app, keep_sel);
        return;
    } else {
        return;
    }
    char err[256] = {0};
    (void)pico_coding_config_set_feature(feat, next_val, false, NULL, err, sizeof(err));
    tui_modal_fill_features(app, keep_sel);
}

static void
tui_modal_open_prompts(tui_app_t* app)
{
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);

    coding_prompt_meta_t items[64];
    size_t               cnt = coding_prompts_discover(ws_copy, items, 64);
    if (cnt == 0) {
        tui_add_system_msg(
            app, "No custom prompt templates found (add ~/.pico-agent/prompts/<name>.md or .pico-agent/prompts/<name>.md).");
        return;
    }
    tui_modal_close(app);
    app->modal_kind = MODAL_PROMPTS;
    app->modal_filterable = true;
    snprintf(app->modal_title, sizeof(app->modal_title), "Custom Prompts (Enter to insert /prompts:<name>)");
    for (size_t i = 0; i < cnt; i++) {
        char desc[200];
        snprintf(desc,
                 sizeof(desc),
                 "[%.16s] %.170s",
                 items[i].source,
                 items[i].description[0] ? items[i].description
                                         : (items[i].argument_hint[0] ? items[i].argument_hint : "prompt template"));
        tui_modal_push(app, items[i].name, desc, items[i].name, items[i].source, false);
    }
    app->dirty = true;
}

static void
tui_modal_open_rewind(tui_app_t* app)
{
    if (tui_is_running(app)) {
        tui_add_system_msg(app, "Cannot /rewind while a task is running.");
        return;
    }
    pthread_mutex_lock(&app->state_lock);
    size_t tc = app->undo_stack.turn_count;
    if (tc == 0) {
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, "No checkpoints available to rewind.");
        return;
    }
    tui_modal_close(app);
    app->modal_kind = MODAL_REWIND;
    app->modal_filterable = false;
    snprintf(app->modal_title, sizeof(app->modal_title), "Rewind Checkpoints (Enter to restore)");
    for (size_t i = tc; i > 0; i--) {
        const pico_undo_turn_t* t = &app->undo_stack.turns[i - 1];
        char                    lbl[160];
        char                    desc[200];
        char                    val[32];
        snprintf(lbl,
                 sizeof(lbl),
                 "#%zu  %.120s",
                 i,
                 t->label[0] ? t->label : "(file edits)");
        const char* first_f = (t->count > 0 && t->files[0].rel_path) ? t->files[0].rel_path : "";
        snprintf(desc,
                 sizeof(desc),
                 "%zu file(s)%s%.120s",
                 t->count,
                 first_f[0] ? ": " : "",
                 first_f);
        snprintf(val, sizeof(val), "%zu", i - 1);
        tui_modal_push(app, lbl, desc, val, "", i == tc);
    }
    pthread_mutex_unlock(&app->state_lock);
    app->dirty = true;
}

static void
derive_exec_rule_prefix(const char* command, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!command || !command[0]) {
        return;
    }
    const char* p = command;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        const char* eq = p;
        while (*eq && (isalnum((unsigned char)*eq) || *eq == '_')) {
            eq++;
        }
        if (eq > p && *eq == '=') {
            p = eq + 1;
            while (*p && !isspace((unsigned char)*p)) {
                p++;
            }
            continue;
        }
        break;
    }
    const char* t1_s = p;
    while (*p && !isspace((unsigned char)*p) && *p != '|' && *p != '&' && *p != ';') {
        p++;
    }
    size_t t1_len = (size_t)(p - t1_s);
    if (t1_len == 0) {
        return;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    const char* t2_s = p;
    size_t      t2_len = 0;
    if (*p && *p != '-' && *p != '|' && *p != '&' && *p != ';' && *p != '\'' && *p != '"' &&
        *p != '/' && *p != '.') {
        while (*p && !isspace((unsigned char)*p) && *p != '|' && *p != '&' && *p != ';') {
            p++;
        }
        t2_len = (size_t)(p - t2_s);
    }
    if (t2_len > 0 && t1_len + 1 + t2_len < cap) {
        snprintf(out, cap, "%.*s %.*s", (int)t1_len, t1_s, (int)t2_len, t2_s);
    } else {
        snprintf(out, cap, "%.*s", (int)(t1_len < cap - 1 ? t1_len : cap - 1), t1_s);
    }
}

static void
reload_exec_policy_from_disk(tui_app_t* app)
{
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&app->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
    pthread_mutex_unlock(&app->state_lock);
    pico_coding_config_t cfg;
    pico_coding_config_load(ws_copy, NULL, &cfg);
    coding_exec_policy_set_rules(cfg.exec_rules, cfg.exec_rule_count);
}

static void
tui_modal_apply_selected(tui_app_t* app)
{
    int idx_map[256];
    int fcnt = tui_modal_filtered_indices(app, idx_map, 256);
    if (fcnt == 0) {
        tui_modal_close(app);
        return;
    }
    if (app->modal_sel >= fcnt) {
        app->modal_sel = 0;
    }
    tui_modal_item_t sel = app->modal_items[idx_map[app->modal_sel]];
    tui_modal_kind_t kind = app->modal_kind;
    tui_modal_close(app);

    if (kind == MODAL_MODEL) {
        char msg[256];
        pthread_mutex_lock(&app->state_lock);
        if (sel.extra[0]) {
            snprintf(app->provider, sizeof(app->provider), "%s", sel.extra);
        }
        snprintf(app->model, sizeof(app->model), "%.127s", sel.value);
        snprintf(msg, sizeof(msg), "Switched model to: %s/%s", app->provider, app->model);
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
    } else if (kind == MODAL_RESUME) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /resume while a task is running.");
            return;
        }
        pico_cli_session_meta_t loaded;
        csilk_json_t*           lhist = NULL;
        if (pico_cli_session_load(sel.value, &loaded, &lhist) == 0 && lhist) {
            pthread_mutex_lock(&app->state_lock);
            csilk_json_free(app->history);
            app->history = lhist;
            snprintf(app->session_id, sizeof(app->session_id), "%s", loaded.id);
            if (loaded.model[0]) {
                snprintf(app->model, sizeof(app->model), "%s", loaded.model);
            }
            if (loaded.provider[0]) {
                snprintf(app->provider, sizeof(app->provider), "%s", loaded.provider);
            }
            if (loaded.reasoning_effort[0]) {
                snprintf(app->reasoning_effort, sizeof(app->reasoning_effort), "%s", loaded.reasoning_effort);
            }
            app->session_total_tokens = loaded.total_tokens;
            app->compact_count = loaded.compact_count;
            app->last_prompt_tokens = loaded.last_prompt_tokens;
            app->active_plan_json[0] = '\0';
            app->session_cost = loaded.total_cost;
            pico_undo_stack_clear(&app->undo_stack);
            tui_rebuild_transcript_from_history_locked(app);
            char msg[160];
            snprintf(msg,
                     sizeof(msg),
                     "Resumed session %s (%zu messages).",
                     app->session_id,
                     csilk_json_array_size(app->history));
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
            app->last_turn_failed = false;
            sb_clear(&app->last_failed_prompt);
            sb_clear(&app->last_failed_display_prompt);
            app->last_failed_image_count = 0;
            pthread_mutex_unlock(&app->state_lock);
        }
    } else if (kind == MODAL_APPROVALS) {
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(sel.value, "plan") == 0) {
            app->sandbox = AI_SANDBOX_READ_ONLY;
            app->approval = AI_APPROVAL_ON_REQUEST;
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Preset set to PLAN (read-only + on-request)");
        } else if (strcmp(sel.value, "edit") == 0) {
            app->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            app->approval = AI_APPROVAL_ON_REQUEST;
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Preset set to EDIT (workspace-write + on-request)");
        } else if (strcmp(sel.value, "auto") == 0) {
            app->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            app->approval = AI_APPROVAL_NEVER;
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Preset set to AUTO (workspace-write + never)");
        } else if (strcmp(sel.value, "danger") == 0) {
            app->sandbox = AI_SANDBOX_DANGER_FULL_ACCESS;
            app->approval = AI_APPROVAL_NEVER;
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Preset set to FULL ACCESS (danger-full-access + never)");
        }
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
    } else if (kind == MODAL_EFFORT) {
        char msg[96];
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(sel.value, "auto") == 0) {
            app->reasoning_effort[0] = '\0';
        } else {
            snprintf(app->reasoning_effort, sizeof(app->reasoning_effort), "%.15s", sel.value);
        }
        snprintf(msg, sizeof(msg), "Reasoning effort set to: %.63s", sel.value);
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
    } else if (kind == MODAL_HIST_SEARCH) {
        sb_clear(&app->input);
        sb_append(&app->input, sel.value);
        app->cursor = app->input.len;
        app->popup_dismissed = true;
        app->dirty = true;
    } else if (kind == MODAL_SKILLS) {
        char   ins[160];
        size_t ilen = (size_t)snprintf(ins, sizeof(ins), "$%.127s ", sel.value);
        sb_reserve(&app->input, ilen);
        if (app->input.len + ilen + 1 <= app->input.cap) {
            if (app->cursor > app->input.len) {
                app->cursor = app->input.len;
            }
            memmove(app->input.data + app->cursor + ilen,
                    app->input.data + app->cursor,
                    app->input.len - app->cursor + 1);
            memcpy(app->input.data + app->cursor, ins, ilen);
            app->input.len += ilen;
            app->cursor += ilen;
        }
        app->popup_dismissed = true;
        app->dirty = true;
    } else if (kind == MODAL_MCP) {
        char ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        size_t tcnt = 0;
        char   err[256] = {0};
        if (coding_local_mcp_test_server(ws_copy, sel.value, &tcnt, err, sizeof(err)) == 0) {
            char msg[256];
            snprintf(msg, sizeof(msg), "MCP '%.100s': OK (%zu tool(s) discovered)", sel.value, tcnt);
            tui_add_system_msg(app, msg);
        } else {
            char msg[384];
            snprintf(msg,
                     sizeof(msg),
                     "MCP '%.100s' error: %.240s",
                     sel.value,
                     err[0] ? err : "connection failed");
            tui_add_error_msg(app, msg);
        }
    } else if (kind == MODAL_PROMPTS) {
        char   ins[160];
        size_t ilen = (size_t)snprintf(ins, sizeof(ins), "/prompts:%.127s ", sel.value);
        sb_clear(&app->input);
        sb_append_n(&app->input, ins, ilen);
        app->cursor = app->input.len;
        app->popup_dismissed = true;
        app->dirty = true;
    } else if (kind == MODAL_PERSONALITY) {
        char err[256] = {0};
        pthread_mutex_lock(&app->state_lock);
        char msg[128];
        if (strcmp(sel.value, "friendly") == 0) {
            snprintf(app->personality, sizeof(app->personality), "friendly");
        } else if (strcmp(sel.value, "terse") == 0) {
            snprintf(app->personality, sizeof(app->personality), "terse");
        } else {
            snprintf(app->personality, sizeof(app->personality), "pragmatic");
        }
        pthread_mutex_unlock(&app->state_lock);
        coding_context_set_overrides(app->personality, NULL, NULL);
        (void)pico_coding_config_set_key("personality", app->personality, false, NULL, err, sizeof(err));
        snprintf(msg, sizeof(msg), "Personality set to '%s'.", app->personality);
        tui_add_system_msg(app, msg);
    } else if (kind == MODAL_FEATURES) {
        tui_toggle_feature_item(app, sel.value, app->modal_sel);
        return;
    } else if (kind == MODAL_THEME) {
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->theme, sizeof(app->theme), "%.15s", sel.value);
        pthread_mutex_unlock(&app->state_lock);
        char msg[96];
        snprintf(msg, sizeof(msg), "Theme set to '%.15s'.", sel.value);
        tui_add_system_msg(app, msg);
    } else if (kind == MODAL_STATUSLINE) {
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(sel.value, "git") == 0) {
            app->status_show_git = !app->status_show_git;
        } else if (strcmp(sel.value, "tokens") == 0) {
            app->status_show_tokens = !app->status_show_tokens;
        } else if (strcmp(sel.value, "effort") == 0) {
            app->status_show_effort = !app->status_show_effort;
        }
        pthread_mutex_unlock(&app->state_lock);
        tui_modal_open_statusline(app);
        return;
    } else if (kind == MODAL_FIND) {
        size_t idx = (size_t)strtoul(sel.value, NULL, 10);
        pthread_mutex_lock(&app->state_lock);
        if (idx < app->entry_count) {
            app->scroll_target_entry = (int)idx;
        }
        pthread_mutex_unlock(&app->state_lock);
        app->dirty = true;
    } else if (kind == MODAL_REWIND) {
        size_t target_count = (size_t)strtoul(sel.value, NULL, 10);
        char   summary[512] = {0};
        size_t hlen = 0;
        int    restored = 0;
        pthread_mutex_lock(&app->state_lock);
        hlen = app->history ? csilk_json_array_size(app->history) : 0;
        restored = pico_undo_rewind_to(
            &app->undo_stack, target_count, summary, sizeof(summary), &hlen);
        if (restored > 0 && app->history && hlen < csilk_json_array_size(app->history)) {
            csilk_json_t* next = csilk_json_array();
            for (size_t i = 0; i < hlen; i++) {
                csilk_json_t* it = csilk_json_array_get(app->history, i);
                if (it) {
                    csilk_json_array_append(next, csilk_json_copy(it));
                }
            }
            csilk_json_free(app->history);
            app->history = next;
        }
        tui_save_session_locked(app);
        char msg[768];
        snprintf(msg,
                 sizeof(msg),
                 "Rewound to checkpoint #%zu (restored %d file(s): %.480s).",
                 target_count + 1,
                 restored,
                 summary[0] ? summary : "none");
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        tui_refresh_git_summary(app);
    }
}

static bool
is_exact_slash_cmd(const char* line)
{
    static const char* const k_exact[] = {
        "/help",     "/mode",      "/approvals", "/permissions", "/effort",
        "/plan",     "/personality", "/features", "/experimental", "/hooks",
        "/review",   "/cwd",       "/sandbox",   "/approval",    "/model",
        "/provider", "/thinking",  "/mouse",     "/retry",       "/search",    "/image",       "/ps",       "/agents",
        "/add-dir",  "/config",    "/debug-config", "/diff",      "/undo",        "/compact",
        "/status",   "/stats",     "/cost",      "/sessions",    "/resume",
        "/fork",     "/skills",    "/mcp",       "/export",      "/copy",
        "/steer",    "/find",      "/theme",     "/statusline",
        "/init",     "/new",       "/clear",     "/exit",        "/quit",
    };
    for (size_t i = 0; i < sizeof(k_exact) / sizeof(k_exact[0]); i++) {
        if (strcmp(line, k_exact[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void
tui_request_cancel_active(tui_app_t* app, bool add_notice)
{
    pthread_mutex_lock(&app->state_lock);
    app->turn_cancel = true;
    pthread_cond_broadcast(&app->approval_cond);
    pthread_cond_broadcast(&app->user_input_cond);
    if (add_notice) {
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Cancelling active task...");
    }
    pthread_mutex_unlock(&app->state_lock);
    (void)coding_subagent_cancel("all", NULL, 0);
}

static void
tui_handle_slash(tui_app_t* app, const char* line)
{
    if (strcmp(line, "/exit") == 0 || strcmp(line, "/quit") == 0) {
        app->quit_requested = true;
        tui_request_cancel_active(app, false);
        return;
    }
    if (strcmp(line, "/help") == 0) {
        sbuf_t b = {0};
        sb_append(&b, "Commands (type / for descriptions):\n");
        for (size_t i = 0; i < SLASH_CMD_COUNT; i += 3) {
            if (i + 2 < SLASH_CMD_COUNT) {
                sb_printf(&b,
                          "  %-22.22s  %-22.22s  %.22s\n",
                          k_slash_cmds[i].cmd,
                          k_slash_cmds[i + 1].cmd,
                          k_slash_cmds[i + 2].cmd);
            } else if (i + 1 < SLASH_CMD_COUNT) {
                sb_printf(&b, "  %-22.22s  %.22s\n", k_slash_cmds[i].cmd, k_slash_cmds[i + 1].cmd);
            } else {
                sb_printf(&b, "  %s\n", k_slash_cmds[i].cmd);
            }
        }
        sb_append(&b,
                  "Syntax: !<cmd> shell  |  @path attach  |  $skill invoke\n"
                  "Keys:   Enter send · Ctrl+J nl · Shift+Tab mode · Ctrl+F find\n"
                  "        Wheel/PgUp/PgDn/Shift+↑↓ scroll · Ctrl+O expand · Alt+M mouse · Alt+R /retry");
        tui_add_system_msg(app, b.data ? b.data : "");
        sb_free(&b);
        return;
    }
    if (strcmp(line, "/mode") == 0) {
        pthread_mutex_lock(&app->state_lock);
        char msg[160];
        snprintf(msg,
                 sizeof(msg),
                 "Current mode: sandbox=%s approval=%s (Shift+Tab cycles plan/edit/auto)",
                 ai_sandbox_mode_to_string(app->sandbox),
                 ai_approval_policy_to_string(app->approval));
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strncmp(line, "/mode ", 6) == 0) {
        const char* m = line + 6;
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(m, "plan") == 0) {
            app->sandbox = AI_SANDBOX_READ_ONLY;
            app->approval = AI_APPROVAL_ON_REQUEST;
            app->plan_mode = true;
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Mode set to PLAN (read-only + on-request)");
        } else if (strcmp(m, "edit") == 0) {
            app->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            app->approval = AI_APPROVAL_ON_REQUEST;
            app->plan_mode = false;
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Mode set to EDIT (workspace-write + on-request)");
        } else if (strcmp(m, "auto") == 0 || strcmp(m, "yolo") == 0) {
            app->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            app->approval = AI_APPROVAL_NEVER;
            app->plan_mode = false;
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Mode set to AUTO (workspace-write + never)");
        } else {
            tui_add_entry_locked(app, ENTRY_ERROR, "Error", "Unknown mode (expected: plan | edit | auto)");
        }
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    if (strcmp(line, "/clear") == 0 || strcmp(line, "/new") == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /clear while a task is running. Press Ctrl+C first.");
            return;
        }
        pthread_mutex_lock(&app->state_lock);
        for (size_t i = 0; i < app->entry_count; i++) {
            sb_free(&app->entries[i].text);
            sb_free(&app->entries[i].output);
        }
        app->entry_count = 0;
        app->scroll_offset = 0;
        app->has_active_asst = false;
        app->has_active_think = false;
        app->active_plan_summary[0] = '\0';
        csilk_json_free(app->history);
        app->history = csilk_json_array();
        ai_approval_session_cache_clear(&app->approval_cache);
        pico_undo_stack_clear(&app->undo_stack);
        coding_subagent_close("all", NULL, 0);
        pico_cli_session_generate_id(app->session_id, sizeof(app->session_id));
        app->session_prompt_tokens = 0;
        app->last_prompt_tokens = 0;
        app->compact_count = 0;
        app->active_plan_json[0] = '\0';
        app->session_completion_tokens = 0;
        app->session_total_tokens = 0;
        app->session_tool_calls = 0;
        app->session_cost = 0.0;
        app->turn_count = 0;
        app->last_turn_failed = false;
        sb_clear(&app->last_failed_prompt);
        sb_clear(&app->last_failed_display_prompt);
        app->last_failed_image_count = 0;
        tui_clear_pasted_chunks(app);
        char msg[160];
        snprintf(msg, sizeof(msg), "Conversation and session approvals cleared. New session: %s", app->session_id);
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    if (strcmp(line, "/cwd") == 0) {
        char msg[PATH_MAX + 32];
        pthread_mutex_lock(&app->state_lock);
        snprintf(msg, sizeof(msg), "Workspace: %s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strncmp(line, "/cwd ", 5) == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot switch workspace while a task is running.");
            return;
        }
        char next_real[PATH_MAX];
        if (realpath(line + 5, next_real)) {
            pthread_mutex_lock(&app->state_lock);
            snprintf(app->workspace_root, sizeof(app->workspace_root), "%s", next_real);
            tui_clear_at_cache(app);
            pthread_mutex_unlock(&app->state_lock);
            tui_refresh_git_summary(app);
            char msg[PATH_MAX + 32];
            snprintf(msg, sizeof(msg), "Workspace switched to: %s", next_real);
            tui_add_system_msg(app, msg);
        } else {
            char msg[512];
            snprintf(msg, sizeof(msg), "Invalid directory: %s", line + 5);
            tui_add_error_msg(app, msg);
        }
        return;
    }
    if (strcmp(line, "/sandbox") == 0) {
        char msg[192];
        pthread_mutex_lock(&app->state_lock);
        snprintf(msg,
                 sizeof(msg),
                 "Sandbox: %s (options: read-only | workspace-write | danger-full-access)",
                 ai_sandbox_mode_to_string(app->sandbox));
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strncmp(line, "/sandbox ", 9) == 0) {
        ai_sandbox_mode_t m = AI_SANDBOX_WORKSPACE_WRITE;
        if (!parse_sandbox_strict(line + 9, &m)) {
            tui_add_error_msg(
                app, "Invalid sandbox mode (expected: read-only | workspace-write | danger-full-access)");
            return;
        }
        pthread_mutex_lock(&app->state_lock);
        app->sandbox = m;
        pthread_mutex_unlock(&app->state_lock);
        char msg[128];
        snprintf(msg, sizeof(msg), "Sandbox mode set to: %s", ai_sandbox_mode_to_string(m));
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/approval") == 0) {
        char msg[192];
        pthread_mutex_lock(&app->state_lock);
        snprintf(msg,
                 sizeof(msg),
                 "Approval: %s (options: untrusted | on-request | on-failure | never)",
                 ai_approval_policy_to_string(app->approval));
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strncmp(line, "/approval ", 10) == 0) {
        ai_approval_policy_t p = AI_APPROVAL_ON_REQUEST;
        if (!parse_approval_strict(line + 10, &p)) {
            tui_add_error_msg(
                app, "Invalid approval policy (expected: untrusted | on-request | on-failure | never)");
            return;
        }
        pthread_mutex_lock(&app->state_lock);
        app->approval = p;
        pthread_mutex_unlock(&app->state_lock);
        char msg[128];
        snprintf(msg, sizeof(msg), "Approval policy set to: %s", ai_approval_policy_to_string(p));
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/approvals") == 0 || strcmp(line, "/permissions") == 0) {
        tui_modal_open_approvals(app);
        return;
    }
    if (strcmp(line, "/effort") == 0) {
        tui_modal_open_effort(app);
        return;
    }
    if (strncmp(line, "/effort ", 8) == 0) {
        const char* ef = line + 8;
        if (strcmp(ef, "auto") == 0) {
            pthread_mutex_lock(&app->state_lock);
            app->reasoning_effort[0] = '\0';
            pthread_mutex_unlock(&app->state_lock);
            tui_add_system_msg(app, "Reasoning effort set to: auto");
        } else if (strcmp(ef, "low") == 0 || strcmp(ef, "medium") == 0 || strcmp(ef, "high") == 0) {
            char msg[96];
            pthread_mutex_lock(&app->state_lock);
            snprintf(app->reasoning_effort, sizeof(app->reasoning_effort), "%s", ef);
            snprintf(msg, sizeof(msg), "Reasoning effort set to: %s", ef);
            pthread_mutex_unlock(&app->state_lock);
            tui_add_system_msg(app, msg);
        } else {
            tui_add_error_msg(app, "Invalid effort (expected: auto | low | medium | high)");
        }
        return;
    }
    if (strcmp(line, "/review") == 0 || strncmp(line, "/review ", 8) == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /review while a task is running.");
            return;
        }
        char* br = NULL;
        char* st = NULL;
        char* df = NULL;
        char  ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);

        if (strncmp(line, "/review ", 8) == 0 && line[8]) {
            char escaped[PATH_MAX * 2];
            char cmd[PATH_MAX * 2 + 64];
            if (!shell_escape_single_quoted(line + 8, escaped, sizeof(escaped))) {
                tui_add_error_msg(app, "Ref too long for /review.");
                return;
            }
            snprintf(cmd, sizeof(cmd), "git diff %s", escaped);
            coding_shell_result_t sres;
            coding_shell_run(ws_copy, NULL, cmd, AI_SANDBOX_READ_ONLY, false, 6000, NULL, NULL, NULL, &sres);
            df = sres.stdout_buf ? strdup(sres.stdout_buf) : strdup("");
            coding_shell_result_free(&sres);
        } else {
            coding_get_git_diff(ws_copy, &br, &st, &df);
        }
        if (!df || !df[0]) {
            tui_add_system_msg(app, "Working tree is clean (nothing to review).");
            free(br);
            free(st);
            free(df);
            return;
        }
        sbuf_t rprompt = {0};
        sb_append(&rprompt,
                  "Review the following git diff carefully. Prioritize real bugs, regressions, security issues, "
                  "and edge cases. Cite file names/lines and keep findings concise.\n\n");
        if (st && st[0]) {
            sb_printf(&rprompt, "[git status]\n%s\n\n", st);
        }
        sb_append(&rprompt, "[git diff]\n```diff\n");
        size_t dlen = strlen(df);
        if (dlen > 24000) {
            sb_append_n(&rprompt, df, 24000);
            sb_append(&rprompt, "\n... (diff truncated)\n");
        } else {
            sb_append_n(&rprompt, df, dlen);
        }
        sb_append(&rprompt, "\n```\n");
        free(br);
        free(st);
        free(df);
        pthread_mutex_lock(&app->state_lock);
        if (app->sandbox != AI_SANDBOX_READ_ONLY) {
            app->saved_sandbox_before_turn = app->sandbox;
            app->sandbox = AI_SANDBOX_READ_ONLY;
            app->restore_sandbox_after_turn = true;
        }
        pthread_mutex_unlock(&app->state_lock);
        tui_start_turn(app, rprompt.data ? rprompt.data : "Review current changes.");
        sb_free(&rprompt);
        return;
    }
    if (strcmp(line, "/model") == 0) {
        tui_modal_open_models(app);
        return;
    }
    if (strncmp(line, "/model ", 7) == 0) {
        const char* arg = line + 7;
        const char* slash = strchr(arg, '/');
        char        msg[256];
        pthread_mutex_lock(&app->state_lock);
        if (slash && slash > arg && slash[1]) {
            size_t plen = (size_t)(slash - arg);
            if (plen >= sizeof(app->provider)) {
                plen = sizeof(app->provider) - 1;
            }
            memcpy(app->provider, arg, plen);
            app->provider[plen] = '\0';
            snprintf(app->model, sizeof(app->model), "%s", slash + 1);
            snprintf(msg, sizeof(msg), "Provider/model set to: %s/%s", app->provider, app->model);
        } else {
            snprintf(app->model, sizeof(app->model), "%s", arg);
            snprintf(msg, sizeof(msg), "Model set to: %s", app->model);
        }
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/provider") == 0) {
        char buf[2048];
        pthread_mutex_lock(&app->state_lock);
        pico_cli_format_models_list(app->provider, app->model, buf, sizeof(buf));
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, buf);
        return;
    }
    if (strncmp(line, "/provider ", 10) == 0) {
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->provider, sizeof(app->provider), "%s", line + 10);
        pthread_mutex_unlock(&app->state_lock);
        char msg[160];
        snprintf(msg, sizeof(msg), "Provider set to: %s", line + 10);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/thinking") == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->enable_thinking = !app->enable_thinking;
        app->show_thinking = !app->show_thinking;
        bool on = app->enable_thinking;
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, on ? "Thinking mode: ON" : "Thinking mode: OFF");
        return;
    }
    if (strcmp(line, "/mouse") == 0 || strncmp(line, "/mouse ", 7) == 0) {
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(line, "/mouse on") == 0) {
            app->mouse_scroll_enabled = true;
        } else if (strcmp(line, "/mouse off") == 0) {
            app->mouse_scroll_enabled = false;
        } else {
            app->mouse_scroll_enabled = !app->mouse_scroll_enabled;
        }
        bool on = app->mouse_scroll_enabled;
        pthread_mutex_unlock(&app->state_lock);
        tui_apply_mouse_scroll_seq(on);
        tui_add_system_msg(app,
                           on ? "SGR mouse capture: ON (hold Shift+drag to select; Alt+M or /mouse off for native drag + alt-scroll)"
                              : "SGR mouse capture: OFF (native drag selection + terminal alternate-scroll enabled)");
        return;
    }
    if (strcmp(line, "/retry") == 0) {
        tui_retry_last_failed_turn(app);
        return;
    }
    if (strcmp(line, "/search") == 0 || strncmp(line, "/search ", 8) == 0) {
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(line, "/search on") == 0) {
            app->enable_web_search = true;
        } else if (strcmp(line, "/search off") == 0) {
            app->enable_web_search = false;
        } else {
            app->enable_web_search = !app->enable_web_search;
        }
        bool on = app->enable_web_search;
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, on ? "Web search: ON (web_search + fetch_webpage enabled)" : "Web search: OFF");
        return;
    }
    if (strcmp(line, "/image") == 0 || strncmp(line, "/image ", 7) == 0) {
        const char* arg = (strncmp(line, "/image ", 7) == 0) ? line + 7 : "";
        while (*arg == ' ') {
            arg++;
        }
        if (!arg[0]) {
            pthread_mutex_lock(&app->state_lock);
            size_t cnt = app->pending_image_count;
            pthread_mutex_unlock(&app->state_lock);
            char msg[128];
            snprintf(msg, sizeof(msg), "Attached images: %zu/%d (use /image <path> or /image clear).", cnt, AI_VISION_MAX_IMAGES);
            tui_add_system_msg(app, msg);
            return;
        }
        if (strcmp(arg, "clear") == 0) {
            pthread_mutex_lock(&app->state_lock);
            app->pending_image_count = 0;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
            tui_add_system_msg(app, "Cleared attached images.");
            return;
        }
        char resolved[PATH_MAX];
        char ierr[256] = {0};
        char ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        if (coding_resolve_path(ws_copy, arg, false, true, false, resolved, sizeof(resolved), ierr, sizeof(ierr)) != 0 ||
            access(resolved, R_OK) != 0) {
            tui_add_error_msg(app, ierr[0] ? ierr : "Image file is not readable.");
            return;
        }
        pthread_mutex_lock(&app->state_lock);
        if (app->pending_image_count >= AI_VISION_MAX_IMAGES) {
            pthread_mutex_unlock(&app->state_lock);
            tui_add_error_msg(app, "Max 3 images can be attached per turn (use /image clear).");
            return;
        }
        snprintf(app->pending_images[app->pending_image_count++], PATH_MAX, "%s", resolved);
        size_t cnt = app->pending_image_count;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        char msg[PATH_MAX + 64];
        snprintf(msg, sizeof(msg), "Attached image [%zu/%d]: %s", cnt, AI_VISION_MAX_IMAGES, resolved);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/ps") == 0 || strncmp(line, "/ps ", 4) == 0) {
        if (strncmp(line, "/ps stop ", 9) == 0) {
            const char* target = line + 9;
            if (strcmp(target, "all") == 0) {
                coding_bg_proc_stop_all();
                tui_add_system_msg(app, "Stopped all background processes.");
            } else {
                int  ec = -1;
                char perr[256] = {0};
                if (coding_bg_proc_stop(target, &ec, perr, sizeof(perr)) == 0) {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "Stopped background process %s (exit %d).", target, ec);
                    tui_add_system_msg(app, msg);
                } else {
                    tui_add_error_msg(app, perr[0] ? perr : "Failed to stop process.");
                }
            }
            return;
        }
        coding_bg_proc_info_t infos[8];
        size_t                n = coding_bg_proc_list(infos, 8);
        if (n == 0) {
            tui_add_system_msg(app, "No background processes.");
        } else {
            sbuf_t b = {0};
            sb_printf(&b, "Background processes (%zu):\n", n);
            for (size_t i = 0; i < n; i++) {
                sb_printf(&b,
                          "  %s  pid=%d  %s  %s\n",
                          infos[i].proc_id,
                          (int)infos[i].pid,
                          infos[i].running ? "running" : "exited",
                          infos[i].command);
            }
            sb_append(&b, "Use /ps stop <id|all> to terminate.");
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
        }
        return;
    }
    if (strcmp(line, "/agents") == 0 || strncmp(line, "/agents ", 8) == 0) {
        const char* arg = (strncmp(line, "/agents ", 8) == 0) ? line + 8 : "";
        while (*arg == ' ') {
            arg++;
        }
        if (strcmp(arg, "auto") == 0 || strncmp(arg, "auto ", 5) == 0) {
            const char* m = (strncmp(arg, "auto ", 5) == 0) ? arg + 5 : "";
            while (*m == ' ') {
                m++;
            }
            if (!m[0]) {
                char cur[16];
                pthread_mutex_lock(&app->state_lock);
                snprintf(cur,
                         sizeof(cur),
                         "%s",
                         app->subagent_auto_mode[0] ? app->subagent_auto_mode : "auto");
                pthread_mutex_unlock(&app->state_lock);
                char msg[96];
                snprintf(msg, sizeof(msg), "Subagent auto_mode: %s (off | auto | aggressive)", cur);
                tui_add_system_msg(app, msg);
                return;
            }
            if (!coding_subagent_auto_mode_is_valid(m)) {
                tui_add_error_msg(app, "Invalid auto mode. Use: off | auto | aggressive");
                return;
            }
            coding_subagent_auto_mode_t parsed = coding_subagent_auto_mode_from_string(m);
            const char*                 norm = coding_subagent_auto_mode_to_string(parsed);
            char                        serr[256] = {0};
            if (pico_coding_config_set_subagent_auto_mode(norm, false, NULL, serr, sizeof(serr)) != 0) {
                tui_add_error_msg(app, serr[0] ? serr : "Failed to save subagents.auto_mode.");
                return;
            }
            pthread_mutex_lock(&app->state_lock);
            snprintf(app->subagent_auto_mode, sizeof(app->subagent_auto_mode), "%s", norm);
            pthread_mutex_unlock(&app->state_lock);
            coding_subagent_set_auto_mode(parsed);
            char msg[96];
            snprintf(msg, sizeof(msg), "Subagent auto_mode updated to: %s", norm);
            tui_add_system_msg(app, msg);
            return;
        }
        if (strncmp(arg, "route ", 6) == 0) {
            const char* task_txt = arg + 6;
            while (*task_txt == ' ') {
                task_txt++;
            }
            if (!task_txt[0]) {
                tui_add_error_msg(app, "Usage: /agents route <task>");
                return;
            }
            char                 ws_copy[PATH_MAX];
            char                 am_copy[16];
            ai_sandbox_mode_t    sb_copy;
            ai_approval_policy_t ap_copy;
            size_t               hcnt = 0;
            size_t               est_tok = 0;
            int                  cw = 0;
            pthread_mutex_lock(&app->state_lock);
            snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
            snprintf(am_copy,
                     sizeof(am_copy),
                     "%s",
                     app->subagent_auto_mode[0] ? app->subagent_auto_mode : "auto");
            sb_copy = app->sandbox;
            ap_copy = app->approval;
            hcnt = app->history ? csilk_json_array_size(app->history) : 0;
            est_tok = app->history ? coding_compact_estimate_history_tokens(app->history) : 0;
            cw = coding_compact_resolve_context_window_for_model(app->context_window, app->model);
            pthread_mutex_unlock(&app->state_lock);

            coding_subagent_route_input_t rin = {
                .workspace_root = ws_copy,
                .user_prompt = task_txt,
                .parent_sandbox = sb_copy,
                .parent_approval = ap_copy,
                .auto_mode = coding_subagent_auto_mode_from_string(am_copy),
                .history_msg_count = hcnt,
                .estimated_context_tokens = est_tok,
                .context_window = cw,
                .subagent_depth = 0,
            };
            coding_subagent_route_t route;
            coding_subagent_route_task(&rin, &route);
            sbuf_t b = {0};
            sb_printf(&b,
                      "Route preview (auto_mode=%s):\n"
                      "  delegate: %s  strategy=%s  confidence=%d%%\n"
                      "  role:     %s%s%s  mode=%s  write_capable=%s\n"
                      "  signals:  %s\n"
                      "  reason:   %s",
                      am_copy,
                      route.should_delegate ? "yes" : "no",
                      coding_subagent_strategy_to_string(route.strategy),
                      route.confidence,
                      route.recommended_role,
                      route.secondary_role[0] ? " + " : "",
                      route.secondary_role[0] ? route.secondary_role : "",
                      ai_sandbox_mode_to_string(route.recommended_mode),
                      route.write_capable ? "yes" : "no",
                      route.matched_signals[0] ? route.matched_signals : "-",
                      route.reason);
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
            return;
        }
        if (strcmp(arg, "defs") == 0) {
            char ws_copy[PATH_MAX];
            pthread_mutex_lock(&app->state_lock);
            snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
            pthread_mutex_unlock(&app->state_lock);
            coding_subagent_def_t defs[32];
            size_t                dn = coding_subagent_discover_defs(ws_copy, defs, 32);
            sbuf_t                b = {0};
            sb_printf(&b, "Available agent definitions (%zu):\n", dn);
            for (size_t i = 0; i < dn; i++) {
                sb_printf(&b,
                          "  %-12s [%s, %s%s] %s\n",
                          defs[i].name,
                          defs[i].source,
                          ai_sandbox_mode_to_string(defs[i].mode),
                          defs[i].auto_invoke ? "" : ", manual",
                          defs[i].description);
                if (defs[i].when_to_use[0]) {
                    sb_printf(&b, "    when: %s\n", defs[i].when_to_use);
                }
                if (defs[i].triggers[0] && strcmp(defs[i].source, "builtin") != 0) {
                    sb_printf(&b, "    triggers: %s\n", defs[i].triggers);
                }
            }
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
            return;
        }
        if (strncmp(arg, "stop ", 5) == 0) {
            const char* target = arg + 5;
            while (*target == ' ') {
                target++;
            }
            char serr[256] = {0};
            if (coding_subagent_close(target, serr, sizeof(serr)) == 0) {
                char msg[160];
                snprintf(msg, sizeof(msg), "Closed subagent(s): %s", target);
                tui_add_system_msg(app, msg);
            } else {
                tui_add_error_msg(app, serr[0] ? serr : "Failed to close subagent.");
            }
            return;
        }
        if (strncmp(arg, "inspect ", 8) == 0) {
            const char* target = arg + 8;
            while (*target == ' ') {
                target++;
            }
            coding_subagent_info_t info;
            char*                  summary = NULL;
            char*                  log = NULL;
            if (coding_subagent_get(target, &info, &summary, &log) != 0) {
                tui_add_error_msg(app, "Subagent not found.");
                return;
            }
            sbuf_t b = {0};
            sb_printf(&b,
                      "Agent:   %s (%s, %s, %s)\n"
                      "Task:    %s\n"
                      "Stats:   %d turn(s), %d iter(s), %d tool(s), %d tok\n",
                      info.agent_id,
                      info.role,
                      coding_subagent_status_to_string(info.status),
                      ai_sandbox_mode_to_string(info.sandbox_mode),
                      info.task_preview,
                      info.turns_completed,
                      info.iterations_done,
                      info.tool_calls_count,
                      info.total_tokens);
            if (info.error[0]) {
                sb_printf(&b, "Error:   %s\n", info.error);
            }
            if (summary && summary[0]) {
                sb_printf(&b, "\nSummary:\n%s\n", summary);
            }
            if (log && log[0]) {
                sb_printf(&b, "\nLog:\n%s", log);
            }
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
            free(summary);
            free(log);
            return;
        }
        coding_subagent_info_t infos[CODING_SUBAGENT_MAX_SLOTS];
        size_t                 n = coding_subagent_list(infos, CODING_SUBAGENT_MAX_SLOTS);
        char                   am_cur[16];
        pthread_mutex_lock(&app->state_lock);
        snprintf(am_cur,
                 sizeof(am_cur),
                 "%s",
                 app->subagent_auto_mode[0] ? app->subagent_auto_mode : "auto");
        pthread_mutex_unlock(&app->state_lock);
        if (n == 0) {
            char msg[160];
            snprintf(msg,
                     sizeof(msg),
                     "No active or recent subagents (auto_mode=%s). Use /agents defs, /agents auto <mode>, or /agents route <task>.",
                     am_cur);
            tui_add_system_msg(app, msg);
        } else {
            sbuf_t b = {0};
            sb_printf(&b, "Subagents (%zu, auto_mode=%s):\n", n, am_cur);
            for (size_t i = 0; i < n; i++) {
                sb_printf(&b,
                          "  %s  %-10s  %-9s  %dT/%dI/%dtok  %s%s\n",
                          infos[i].agent_id,
                          infos[i].role,
                          coding_subagent_status_to_string(infos[i].status),
                          infos[i].turns_completed,
                          infos[i].iterations_done,
                          infos[i].total_tokens,
                          infos[i].current_tool[0] ? "-> " : "",
                          infos[i].current_tool[0] ? infos[i].current_tool : infos[i].task_preview);
            }
            sb_append(&b, "Use /agents inspect <id>, /agents stop <id|all>, /agents auto <mode>, /agents route <task>, or /agents defs.");
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
        }
        return;
    }
    if (strncmp(line, "/add-dir ", 9) == 0) {
        const char* darg = line + 9;
        while (*darg == ' ') {
            darg++;
        }
        char        real[PATH_MAX];
        struct stat st;
        if (!darg[0] || !realpath(darg, real) || stat(real, &st) != 0 || !S_ISDIR(st.st_mode)) {
            tui_add_error_msg(app, "Directory does not exist.");
            return;
        }
        pthread_mutex_lock(&app->state_lock);
        bool exists = false;
        for (size_t i = 0; i < app->extra_writable_dir_count; i++) {
            if (strcmp(app->extra_writable_dirs[i], real) == 0) {
                exists = true;
                break;
            }
        }
        if (!exists && app->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS) {
            snprintf(app->extra_writable_dirs[app->extra_writable_dir_count++], PATH_MAX, "%s", real);
            char msg[PATH_MAX + 64];
            snprintf(msg, sizeof(msg), "Added writable directory: %s", real);
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
        } else if (exists) {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Directory already in extra writable dirs.");
        } else {
            tui_add_entry_locked(app, ENTRY_ERROR, "Error", "Max extra writable directories reached.");
        }
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    if (strcmp(line, "/config") == 0) {
        char ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        pico_coding_config_t cfg;
        pico_coding_config_load(ws_copy, NULL, &cfg);
        ai_shell_env_policy_t ep;
        coding_shell_env_policy_get(&ep);
        ai_exec_policy_rule_t rules[AI_MAX_EXEC_POLICY_RULES];
        size_t                rcnt = coding_exec_policy_get_rules(rules, AI_MAX_EXEC_POLICY_RULES);
        char                  msg[1280];
        pthread_mutex_lock(&app->state_lock);
        snprintf(msg,
                 sizeof(msg),
                 "Provider/Model:   %s / %s (effort: %s)\n"
                 "Sandbox/Approval: %s / %s (%s, net: %s)\n"
                 "Web search:       %s | Auto-compact: %d%% | Bell: %s | Mouse: %s\n"
                 "Max turns:        %d\n"
                 "Env policy:       %s | ExecPolicy rules: %zu | History: %s\n"
                 "Verbosity:        %s | Doc budget: %d bytes\n"
                 "Notify hook:      %s\n"
                 "Extra write dirs: %zu",
                 app->provider[0] ? app->provider : "(default)",
                 app->model[0] ? app->model : "(default)",
                 app->reasoning_effort[0] ? app->reasoning_effort : "auto",
                 ai_sandbox_mode_to_string(app->sandbox),
                 ai_approval_policy_to_string(app->approval),
                 tui_sandbox_backend_label(app),
                 (cfg.has_sandbox_network && cfg.sandbox_network_access) ? "allow" : "blocked",
                 app->enable_web_search ? "on" : "off",
                 app->auto_compact_pct > 0 ? app->auto_compact_pct : 0,
                 app->enable_bell ? "on" : "off",
                 app->mouse_scroll_enabled ? "on" : "off",
                 app->max_turns > 0 ? app->max_turns : AI_CODING_DEFAULT_MAX_TURNS,
                 ai_env_policy_mode_to_string(ep.mode),
                 rcnt,
                 app->history_disabled ? "none" : "save-all",
                 cfg.model_verbosity[0] ? cfg.model_verbosity : "default",
                 cfg.project_doc_max_bytes > 0 ? cfg.project_doc_max_bytes : 32768,
                 app->notify_cmd[0] ? app->notify_cmd : "(none)",
                 app->extra_writable_dir_count);
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/debug-config") == 0) {
        char ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);

        pico_coding_config_t cfg;
        pico_coding_config_load(ws_copy, NULL, &cfg);
        sbuf_t b = {0};
        sb_printf(&b, "Workspace: %s\n", ws_copy);
        sb_printf(&b,
                  "Trust:     %s (restricted: %s)\n",
                  cfg.workspace_trust_level[0] ? cfg.workspace_trust_level : "unset",
                  cfg.workspace_trust_restricted ? "yes" : "no");
        sb_append(&b, "Config layers:\n");
        const char* env_ph = getenv("PICO_AGENT_HOME");
        const char* home = getenv("HOME");
        char        ph[PATH_MAX] = {0};
        if (env_ph && env_ph[0]) {
            snprintf(ph, sizeof(ph), "%s", env_ph);
        } else if (home && home[0]) {
            snprintf(ph, sizeof(ph), "%s/.pico-agent", home);
        }
        char lpath[PATH_MAX + 64];
        if (!env_ph && home && home[0]) {
            snprintf(lpath, sizeof(lpath), "%s/.codex/config.toml", home);
            sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
        }
        if (ph[0]) {
            snprintf(lpath, sizeof(lpath), "%s/config.toml", ph);
            sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
            snprintf(lpath, sizeof(lpath), "%s/config.json", ph);
            sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
        }
        snprintf(lpath, sizeof(lpath), "%s/.codex/config.toml", ws_copy);
        sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
        snprintf(lpath, sizeof(lpath), "%s/.pico-agent/config.toml", ws_copy);
        sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
        snprintf(lpath, sizeof(lpath), "%s/.pico-agent/config.json", ws_copy);
        sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);

        coding_local_mcp_server_info_t mcps[32];
        size_t                         mcp_cnt = coding_local_mcp_list_servers(ws_copy, mcps, 32);
        char                           inst_paths[34][PATH_MAX];
        size_t                         inst_cnt = coding_discover_instruction_files(ws_copy, inst_paths, 34);
        sb_printf(&b,
                  "Policy:    backend=%s (landlock abi=%d) | net=%s | mouse=%s | history=%s | verbosity=%s | doc_max=%d\n"
                  "Counts:    rules=%zu | hooks=%zu | mcp_servers=%zu | instructions=%zu\n",
                  tui_sandbox_backend_label(app),
                  app->landlock_abi,
                  (cfg.has_sandbox_network && cfg.sandbox_network_access) ? "allow" : "blocked",
                  cfg.tui_mouse_scroll ? "on" : "off",
                  cfg.history_disabled ? "none" : "save-all",
                  cfg.model_verbosity[0] ? cfg.model_verbosity : "default",
                  cfg.project_doc_max_bytes > 0 ? cfg.project_doc_max_bytes : 32768,
                  cfg.exec_rule_count,
                  coding_hooks_total_count(),
                  mcp_cnt,
                  inst_cnt);
        sb_append(&b, "Instruction files:\n");
        if (inst_cnt == 0) {
            sb_append(&b, "  (none)");
        } else {
            for (size_t i = 0; i < inst_cnt; i++) {
                sb_printf(&b, "  - %s%s", inst_paths[i], i + 1 < inst_cnt ? "\n" : "");
            }
        }
        tui_add_system_msg(app, b.data ? b.data : "");
        sb_free(&b);
        return;
    }
    if (strcmp(line, "/undo") == 0 || strncmp(line, "/undo ", 6) == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /undo while a task is running.");
            return;
        }
        int steps = 1;
        if (strncmp(line, "/undo ", 6) == 0) {
            steps = atoi(line + 6);
            if (steps < 1) {
                steps = 1;
            }
            if (steps > PICO_UNDO_MAX_TURNS) {
                steps = PICO_UNDO_MAX_TURNS;
            }
        }
        int    total_files = 0;
        int    undone_turns = 0;
        char   last_summary[512] = {0};
        size_t hlen = 0;
        pthread_mutex_lock(&app->state_lock);
        for (int s = 0; s < steps; s++) {
            char summary[512] = {0};
            hlen = app->history ? csilk_json_array_size(app->history) : 0;
            int cnt = pico_undo_pop_and_restore(&app->undo_stack, summary, sizeof(summary), &hlen);
            if (cnt <= 0) {
                break;
            }
            total_files += cnt;
            undone_turns++;
            snprintf(last_summary, sizeof(last_summary), "%s", summary);
            if (app->history && hlen < csilk_json_array_size(app->history)) {
                csilk_json_t* next = csilk_json_array();
                for (size_t i = 0; i < hlen; i++) {
                    csilk_json_t* it = csilk_json_array_get(app->history, i);
                    if (it) {
                        csilk_json_array_append(next, csilk_json_copy(it));
                    }
                }
                csilk_json_free(app->history);
                app->history = next;
            }
        }
        if (total_files > 0) {
            tui_save_session_locked(app);
            char msg[640];
            if (undone_turns == 1) {
                snprintf(msg, sizeof(msg), "Undid %d file(s): %s", total_files, last_summary);
            } else {
                snprintf(msg, sizeof(msg), "Undid %d file(s) across %d turn(s): %s", total_files, undone_turns, last_summary);
            }
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
        } else {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Nothing to undo.");
        }
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        if (total_files > 0) {
            tui_refresh_git_summary(app);
        }
        return;
    }
    if (strcmp(line, "/compact") == 0 || strncmp(line, "/compact ", 9) == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /compact while a task is running.");
            return;
        }
        tui_join_previous_worker(app);
        const char* focus = (strncmp(line, "/compact ", 9) == 0) ? line + 9 : "";
        pthread_mutex_lock(&app->state_lock);
        if (app->turn_running) {
            pthread_mutex_unlock(&app->state_lock);
            tui_add_system_msg(app, "Cannot /compact while a task is running.");
            return;
        }
        snprintf(app->compact_focus, sizeof(app->compact_focus), "%s", focus ? focus : "");
        app->turn_cancel = false;
        app->turn_running = true;
        app->shell_mode = false;
        app->compact_mode = true;
        app->turn_start_sec = time(NULL);
        app->turn_started_ms = tui_monotonic_ms();
        snprintf(app->active_status_text, sizeof(app->active_status_text), "Compacting context");
        if (pthread_create(&app->turn_thread, NULL, tui_compact_worker, app) == 0) {
            app->turn_thread_valid = true;
        } else {
            app->turn_running = false;
            app->compact_mode = false;
            tui_add_entry_locked(app, ENTRY_ERROR, "Error", "Failed to spawn compact worker thread");
        }
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        tui_wake(app);
        return;
    }
    if (strcmp(line, "/fork") == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /fork while a task is running.");
            return;
        }
        char old_id[64] = {0};
        char msg[192];
        pthread_mutex_lock(&app->state_lock);
        snprintf(old_id, sizeof(old_id), "%s", app->session_id);
        pico_cli_session_generate_id(app->session_id, sizeof(app->session_id));
        tui_save_session_locked(app);
        snprintf(msg, sizeof(msg), "Forked session %s -> %s.", old_id, app->session_id);
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    if (strcmp(line, "/rewind") == 0) {
        tui_modal_open_rewind(app);
        return;
    }
    if (strcmp(line, "/prompts") == 0) {
        tui_modal_open_prompts(app);
        return;
    }
    if (strncmp(line, "/rename ", 8) == 0) {
        const char* title = line + 8;
        while (*title == ' ') {
            title++;
        }
        if (!title[0]) {
            tui_add_error_msg(app, "Usage: /rename <title>");
            return;
        }
        char msg[192];
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->session_title, sizeof(app->session_title), "%.127s", title);
        tui_save_session_locked(app);
        snprintf(msg, sizeof(msg), "Session renamed to: %s", app->session_title);
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    if (strcmp(line, "/rules") == 0 || strncmp(line, "/rules ", 7) == 0) {
        if (strcmp(line, "/rules") == 0 || strcmp(line, "/rules list") == 0) {
            ai_exec_policy_rule_t rules[AI_MAX_EXEC_POLICY_RULES];
            size_t rcnt = coding_exec_policy_get_rules(rules, AI_MAX_EXEC_POLICY_RULES);
            if (rcnt == 0) {
                tui_add_system_msg(app, "No exec_policy rules active. Use /rules allow|prompt|forbid <prefix>");
            } else {
                sbuf_t b = {0};
                sb_append(&b, "Active exec_policy rules:\n");
                for (size_t i = 0; i < rcnt; i++) {
                    const char* a = rules[i].action == AI_EXEC_RULE_ALLOW ? "allow" :
                                    (rules[i].action == AI_EXEC_RULE_FORBID ? "forbid" : "prompt");
                    if (rules[i].justification[0]) {
                        sb_printf(&b, "  %-8s %s (%s)\n", a, rules[i].prefix, rules[i].justification);
                    } else {
                        sb_printf(&b, "  %-8s %s\n", a, rules[i].prefix);
                    }
                }
                tui_add_system_msg(app, b.data ? b.data : "");
                sb_free(&b);
            }
            return;
        }
        const char* arg = line + 7;
        while (*arg == ' ') arg++;
        const char* sp = strchr(arg, ' ');
        if (!sp) {
            tui_add_error_msg(app, "Usage: /rules [list | allow|prompt|forbid|remove <prefix>]");
            return;
        }
        size_t alen = (size_t)(sp - arg);
        char   act_s[32] = {0};
        if (alen >= sizeof(act_s)) alen = sizeof(act_s) - 1;
        memcpy(act_s, arg, alen);
        const char* prefix = sp + 1;
        while (*prefix == ' ') prefix++;
        if (!prefix[0]) {
            tui_add_error_msg(app, "Rule prefix cannot be empty.");
            return;
        }
        char ws_copy[PATH_MAX];
        char err[256] = {0};
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        if (strcasecmp(act_s, "remove") == 0 || strcasecmp(act_s, "rm") == 0) {
            if (pico_coding_config_remove_exec_rule(prefix, false, ws_copy, err, sizeof(err)) != 0) {
                tui_add_error_msg(app, err[0] ? err : "Failed to remove rule.");
            } else {
                reload_exec_policy_from_disk(app);
                char msg[256];
                snprintf(msg, sizeof(msg), "Removed exec_policy rule: %s", prefix);
                tui_add_system_msg(app, msg);
            }
            return;
        }
        ai_exec_rule_action_t act = AI_EXEC_RULE_NONE;
        if (strcasecmp(act_s, "allow") == 0) act = AI_EXEC_RULE_ALLOW;
        else if (strcasecmp(act_s, "prompt") == 0) act = AI_EXEC_RULE_PROMPT;
        else if (strcasecmp(act_s, "forbid") == 0 || strcasecmp(act_s, "deny") == 0) act = AI_EXEC_RULE_FORBID;
        if (act == AI_EXEC_RULE_NONE) {
            tui_add_error_msg(app, "Invalid action (expected allow|prompt|forbid|remove).");
            return;
        }
        if (pico_coding_config_persist_exec_rule(prefix, act, false, ws_copy, err, sizeof(err)) != 0) {
            tui_add_error_msg(app, err[0] ? err : "Failed to save rule.");
        } else {
            reload_exec_policy_from_disk(app);
            char msg[256];
            snprintf(msg, sizeof(msg), "Saved exec_policy rule: %s %s", act_s, prefix);
            tui_add_system_msg(app, msg);
        }
        return;
    }
    if (strcmp(line, "/skills") == 0) {
        tui_modal_open_skills(app);
        return;
    }
    if (strcmp(line, "/plan") == 0 || strncmp(line, "/plan ", 6) == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->sandbox = AI_SANDBOX_READ_ONLY;
        app->approval = AI_APPROVAL_ON_REQUEST;
        app->plan_mode = true;
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Mode set to PLAN (read-only + on-request)");
        pthread_mutex_unlock(&app->state_lock);
        app->dirty = true;
        if (strncmp(line, "/plan ", 6) == 0) {
            const char* task = line + 6;
            while (*task == ' ' || *task == '\t') {
                task++;
            }
            if (*task) {
                if (tui_is_running(app)) {
                    tui_add_system_msg(app, "Task is already running; prompt not submitted.");
                } else {
                    tui_start_turn(app, task);
                }
            }
        }
        return;
    }
    if (strcmp(line, "/personality") == 0) {
        tui_modal_open_personality(app);
        return;
    }
    if (strncmp(line, "/personality ", 13) == 0) {
        const char* p = line + 13;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strcmp(p, "pragmatic") != 0 && strcmp(p, "friendly") != 0 && strcmp(p, "terse") != 0) {
            tui_add_system_msg(app, "Usage: /personality [pragmatic|friendly|terse]");
            return;
        }
        char err[256] = {0};
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->personality, sizeof(app->personality), "%s", p);
        pthread_mutex_unlock(&app->state_lock);
        coding_context_set_overrides(p, NULL, NULL);
        (void)pico_coding_config_set_key("personality", p, false, NULL, err, sizeof(err));
        char msg[128];
        snprintf(msg, sizeof(msg), "Personality set to '%s'.", p);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/features") == 0 || strcmp(line, "/experimental") == 0) {
        tui_modal_open_features(app);
        return;
    }
    if (strcmp(line, "/theme") == 0) {
        tui_modal_open_theme(app);
        return;
    }
    if (strncmp(line, "/theme ", 7) == 0) {
        const char* t = line + 7;
        while (*t == ' ' || *t == '\t') {
            t++;
        }
        if (strcmp(t, "codex") != 0 && strcmp(t, "nord") != 0 && strcmp(t, "mono") != 0) {
            tui_add_system_msg(app, "Usage: /theme [codex|nord|mono]");
            return;
        }
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->theme, sizeof(app->theme), "%s", t);
        pthread_mutex_unlock(&app->state_lock);
        char msg[96];
        snprintf(msg, sizeof(msg), "Theme set to '%s'.", t);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/statusline") == 0) {
        tui_modal_open_statusline(app);
        return;
    }
    if (strncmp(line, "/statusline ", 12) == 0) {
        const char* s = line + 12;
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        char msg[128];
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(s, "git") == 0) {
            app->status_show_git = !app->status_show_git;
            snprintf(msg, sizeof(msg), "Statusline git: %s", app->status_show_git ? "on" : "off");
        } else if (strcmp(s, "tokens") == 0) {
            app->status_show_tokens = !app->status_show_tokens;
            snprintf(msg, sizeof(msg), "Statusline tokens: %s", app->status_show_tokens ? "on" : "off");
        } else if (strcmp(s, "effort") == 0) {
            app->status_show_effort = !app->status_show_effort;
            snprintf(msg, sizeof(msg), "Statusline effort: %s", app->status_show_effort ? "on" : "off");
        } else if (strcmp(s, "reset") == 0) {
            app->status_show_git = true;
            app->status_show_tokens = true;
            app->status_show_effort = true;
            snprintf(msg, sizeof(msg), "Statusline reset to all segments enabled.");
        } else {
            snprintf(msg, sizeof(msg), "Usage: /statusline [git|tokens|effort|reset]");
        }
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/find") == 0) {
        tui_modal_open_find(app);
        return;
    }
    if (strncmp(line, "/find ", 6) == 0) {
        const char* q = line + 6;
        while (*q == ' ' || *q == '\t') {
            q++;
        }
        if (!q[0]) {
            tui_modal_open_find(app);
            return;
        }
        size_t hits = 0;
        size_t last_idx = 0;
        pthread_mutex_lock(&app->state_lock);
        for (size_t i = 0; i < app->entry_count; i++) {
            const tui_entry_t* e = &app->entries[i];
            if ((e->title[0] && strcasestr(e->title, q) != NULL) ||
                (e->text.data && strcasestr(e->text.data, q) != NULL) ||
                (e->output.data && strcasestr(e->output.data, q) != NULL)) {
                hits++;
                last_idx = i;
            }
        }
        pthread_mutex_unlock(&app->state_lock);
        char msg[256];
        snprintf(msg, sizeof(msg), "Found %zu match(es) for '%.120s'.", hits, q);
        tui_add_system_msg(app, msg);
        if (hits > 0) {
            pthread_mutex_lock(&app->state_lock);
            app->scroll_target_entry = (int)last_idx;
            snprintf(app->find_status, sizeof(app->find_status), "%s", msg);
            pthread_mutex_unlock(&app->state_lock);
            app->dirty = true;
        }
        return;
    }
    if (strncmp(line, "/steer ", 7) == 0) {
        const char* msg = line + 7;
        while (*msg == ' ' || *msg == '\t') {
            msg++;
        }
        if (!msg[0]) {
            tui_add_system_msg(app, "Usage: /steer <instruction>");
            return;
        }
        if (tui_is_running(app)) {
            pthread_mutex_lock(&app->state_lock);
            if (app->steer_prompt.len > 0) {
                sb_append(&app->steer_prompt, "\n");
            }
            sb_append(&app->steer_prompt, msg);
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
            tui_add_system_msg(app, "Steer message queued for next tool boundary.");
        } else {
            tui_start_turn(app, msg);
        }
        return;
    }
    if (strcmp(line, "/hooks") == 0) {
        ai_coding_hooks_t hk;
        coding_hooks_get(&hk);
        bool   en = coding_hooks_is_enabled();
        sbuf_t b = {0};
        sb_printf(&b, "Lifecycle hooks: %s\n", en ? "enabled" : "disabled");
        sb_printf(&b, "  SessionStart     (%zu)\n", hk.session_start_count);
        for (size_t i = 0; i < hk.session_start_count; i++) {
            sb_printf(&b, "    - %s\n", hk.session_start[i]);
        }
        sb_printf(&b, "  UserPromptSubmit (%zu)\n", hk.user_prompt_submit_count);
        for (size_t i = 0; i < hk.user_prompt_submit_count; i++) {
            sb_printf(&b, "    - %s\n", hk.user_prompt_submit[i]);
        }
        sb_printf(&b, "  PreToolUse       (%zu)\n", hk.pre_tool_use_count);
        for (size_t i = 0; i < hk.pre_tool_use_count; i++) {
            if (hk.pre_tool_matchers[i][0]) {
                sb_printf(&b, "    - [%s] %s\n", hk.pre_tool_matchers[i], hk.pre_tool_use[i]);
            } else {
                sb_printf(&b, "    - %s\n", hk.pre_tool_use[i]);
            }
        }
        sb_printf(&b, "  PostToolUse      (%zu)\n", hk.post_tool_use_count);
        for (size_t i = 0; i < hk.post_tool_use_count; i++) {
            if (hk.post_tool_matchers[i][0]) {
                sb_printf(&b, "    - [%s] %s\n", hk.post_tool_matchers[i], hk.post_tool_use[i]);
            } else {
                sb_printf(&b, "    - %s\n", hk.post_tool_use[i]);
            }
        }
        sb_printf(&b, "  Stop             (%zu)\n", hk.stop_count);
        for (size_t i = 0; i < hk.stop_count; i++) {
            sb_printf(&b, "    - %s\n", hk.stop[i]);
        }
        sb_printf(&b, "  PreCompact       (%zu)\n", hk.pre_compact_count);
        for (size_t i = 0; i < hk.pre_compact_count; i++) {
            sb_printf(&b, "    - %s\n", hk.pre_compact[i]);
        }
        sb_printf(&b, "  PostCompact      (%zu)\n", hk.post_compact_count);
        for (size_t i = 0; i < hk.post_compact_count; i++) {
            sb_printf(&b, "    - %s\n", hk.post_compact[i]);
        }
        sb_append(&b, "  Note: workspace hooks are ignored when workspace trust_level is restricted.");
        tui_add_system_msg(app, b.data ? b.data : "No hooks configured.");
        sb_free(&b);
        return;
    }
    if (strcmp(line, "/mcp") == 0) {
        tui_modal_open_mcp(app);
        return;
    }
    if (strcmp(line, "/status") == 0 || strcmp(line, "/stats") == 0 || strcmp(line, "/cost") == 0) {
        char                           ws_copy[PATH_MAX];
        char                           inst_paths[34][PATH_MAX];
        coding_skill_meta_t            sk_tmp[64];
        coding_local_mcp_server_info_t mcp_tmp[32];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        size_t inst_cnt = coding_discover_instruction_files(ws_copy, inst_paths, 34);
        size_t sk_cnt = coding_skills_discover(ws_copy, sk_tmp, 64);
        coding_prompt_meta_t pr_tmp[64];
        size_t pr_cnt = coding_prompts_discover(ws_copy, pr_tmp, 64);
        size_t mcp_cnt = coding_local_mcp_list_servers(ws_copy, mcp_tmp, 32);
        ai_exec_policy_rule_t r_tmp[AI_MAX_EXEC_POLICY_RULES];
        size_t rule_cnt = coding_exec_policy_get_rules(r_tmp, AI_MAX_EXEC_POLICY_RULES);
        char   trust_lvl[16] = {0};
        pico_coding_config_get_trust(ws_copy, trust_lvl, sizeof(trust_lvl));
        coding_bg_proc_info_t bg_tmp[8];
        size_t                bg_cnt = coding_bg_proc_list(bg_tmp, 8);
        coding_subagent_info_t sa_tmp[CODING_SUBAGENT_MAX_SLOTS];
        size_t                 sa_cnt = coding_subagent_list(sa_tmp, CODING_SUBAGENT_MAX_SLOTS);
        size_t                 sa_run = 0;
        for (size_t si = 0; si < sa_cnt; si++) {
            if (sa_tmp[si].status == CODING_SUBAGENT_RUNNING) {
                sa_run++;
            }
        }
        coding_subagent_def_t sa_defs[32];
        size_t                sa_def_cnt = coding_subagent_discover_defs(ws_copy, sa_defs, 32);

        size_t hook_cnt = coding_hooks_total_count();
        char msg[PATH_MAX + 1344];
        pthread_mutex_lock(&app->state_lock);
        snprintf(msg,
                 sizeof(msg),
                 "Session:   %s%s%s%s\n"
                 "Workspace: %s (trust: %s)\n"
                 "Mode:      %s / %s (%s)\n"
                 "Model:     %s%s%s (effort: %s, personality: %s)\n"
                 "Context:   %zu AGENTS.md | Skills: %zu | Prompts: %zu | MCP: %zu | Rules: %zu | Add-dirs: %zu\n"
                 "Runtime:   Web search: %s | Hooks: %zu (%s) | MCP pool: %s | Bg: %zu | Subagents: %zu/%zu (%zu defs) | Undo: %zu | Compact: %d%%\n"
                 "Messages:  %zu (~%zu eff. ctx tokens / %d win, compacted %d×)\n"
                 "Usage:     %d turns, %d tools, %d tok (%d in / %d out), $%.4f",
                 app->session_id,
                 app->session_title[0] ? " — " : "",
                 app->session_title,
                 app->ephemeral ? " (ephemeral)" : "",
                 app->workspace_root,
                 trust_lvl[0] ? trust_lvl : "unset",
                 ai_sandbox_mode_to_string(app->sandbox),
                 ai_approval_policy_to_string(app->approval),
                 tui_sandbox_backend_label(app),
                 app->provider[0] ? app->provider : "default",
                 app->model[0] ? "/" : "",
                 app->model[0] ? app->model : "",
                 app->reasoning_effort[0] ? app->reasoning_effort : "auto",
                 app->personality[0] ? app->personality : "pragmatic",
                 inst_cnt,
                 sk_cnt,
                 pr_cnt,
                 mcp_cnt,
                 rule_cnt,
                 app->extra_writable_dir_count,
                 app->enable_web_search ? "on" : "off",
                 hook_cnt,
                 coding_hooks_is_enabled() ? "on" : "off",
                 coding_local_mcp_is_pool_enabled() ? "on" : "off",
                 bg_cnt,
                 sa_run,
                 sa_cnt,
                 sa_def_cnt,
                 app->undo_stack.turn_count,
                 app->auto_compact_pct > 0 ? app->auto_compact_pct : 0,
                 app->history ? csilk_json_array_size(app->history) : 0,
                 coding_compact_effective_context_tokens(
                     coding_compact_estimate_history_tokens(app->history),
                     app->last_prompt_tokens),
                 coding_compact_resolve_context_window_for_model(app->context_window, app->model),
                 app->compact_count,
                 app->turn_count,
                 app->session_tool_calls,
                 app->session_total_tokens,
                 app->session_prompt_tokens,
                 app->session_completion_tokens,
                 app->session_cost);
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return;
    }
    if (strcmp(line, "/sessions") == 0 || strcmp(line, "/sessions all") == 0) {
        bool                    all = (strcmp(line, "/sessions all") == 0);
        char                    ws_filter[PATH_MAX];
        pico_cli_session_meta_t items[12];
        pthread_mutex_lock(&app->state_lock);
        app->last_sessions_all = all;
        snprintf(ws_filter, sizeof(ws_filter), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        int cnt = pico_cli_session_list(all ? NULL : ws_filter, items, 12);
        if (cnt == 0) {
            tui_add_system_msg(app, "No saved sessions found.");
        } else {
            sbuf_t b = {0};
            sb_printf(&b, "Saved sessions (%s):\n", all ? "all workspaces" : "this workspace");
            for (int i = 0; i < cnt; i++) {
                if (items[i].git_branch[0]) {
                    sb_printf(&b,
                              "  [%d] %s  [%s] (%d msgs, %d tok)  %s\n",
                              i + 1,
                              items[i].id,
                              items[i].git_branch,
                              items[i].message_count,
                              items[i].total_tokens,
                              items[i].title[0] ? items[i].title : "(untitled)");
                } else {
                    sb_printf(&b,
                              "  [%d] %s  (%d msgs, %d tok)  %s\n",
                              i + 1,
                              items[i].id,
                              items[i].message_count,
                              items[i].total_tokens,
                              items[i].title[0] ? items[i].title : "(untitled)");
                }
            }
            sb_append(&b, "Use /resume <index|id> to switch.");
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
        }
        return;
    }
    if (strcmp(line, "/resume") == 0) {
        tui_modal_open_resume(app);
        return;
    }
    if (strncmp(line, "/resume ", 8) == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /resume while a task is running.");
            return;
        }
        const char* arg = line + 8;
        char        target[64] = {0};
        int         idx = atoi(arg);
        if (idx > 0 && idx <= 12) {
            pico_cli_session_meta_t items[12];
            char                    ws_copy[PATH_MAX];
            bool                    use_all = false;
            pthread_mutex_lock(&app->state_lock);
            use_all = app->last_sessions_all;
            snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
            pthread_mutex_unlock(&app->state_lock);
            int cnt = pico_cli_session_list(use_all ? NULL : ws_copy, items, 12);
            if (idx <= cnt) {
                snprintf(target, sizeof(target), "%s", items[idx - 1].id);
            }
        }
        if (!target[0]) {
            snprintf(target, sizeof(target), "%s", arg);
        }
        pico_cli_session_meta_t loaded;
        csilk_json_t*           lhist = NULL;
        if (pico_cli_session_load(target, &loaded, &lhist) == 0 && lhist) {
            pthread_mutex_lock(&app->state_lock);
            csilk_json_free(app->history);
            app->history = lhist;
            snprintf(app->session_id, sizeof(app->session_id), "%s", loaded.id);
            if (loaded.model[0]) {
                snprintf(app->model, sizeof(app->model), "%s", loaded.model);
            }
            if (loaded.provider[0]) {
                snprintf(app->provider, sizeof(app->provider), "%s", loaded.provider);
            }
            app->session_total_tokens = loaded.total_tokens;
            app->compact_count = loaded.compact_count;
            app->last_prompt_tokens = loaded.last_prompt_tokens;
            app->active_plan_json[0] = '\0';
            app->session_cost = loaded.total_cost;
            pico_undo_stack_clear(&app->undo_stack);
            tui_rebuild_transcript_from_history_locked(app);
            char msg[160];
            snprintf(msg,
                     sizeof(msg),
                     "Resumed session %s (%zu messages).",
                     app->session_id,
                     csilk_json_array_size(app->history));
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
            app->last_turn_failed = false;
            sb_clear(&app->last_failed_prompt);
            sb_clear(&app->last_failed_display_prompt);
            app->last_failed_image_count = 0;
            pthread_mutex_unlock(&app->state_lock);
        } else {
            char msg[160];
            snprintf(msg, sizeof(msg), "Session not found: %s", arg);
            tui_add_error_msg(app, msg);
        }
        return;
    }
    if (strcmp(line, "/export") == 0 || strncmp(line, "/export ", 8) == 0) {
        char out_path[PATH_MAX + 128];
        char ws_copy[PATH_MAX];
        char model_copy[128];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        snprintf(model_copy, sizeof(model_copy), "%s", app->model);
        if (strncmp(line, "/export ", 8) == 0 && line[8]) {
            if (line[8] == '/') {
                snprintf(out_path, sizeof(out_path), "%s", line + 8);
            } else {
                snprintf(out_path, sizeof(out_path), "%s/%s", ws_copy, line + 8);
            }
        } else {
            snprintf(out_path, sizeof(out_path), "%s/pico-session-%s.md", ws_copy, app->session_id);
        }
        int rc = pico_cli_export_markdown(out_path, ws_copy, model_copy, app->history);
        pthread_mutex_unlock(&app->state_lock);
        char msg[PATH_MAX + 256];
        if (rc == 0) {
            snprintf(msg, sizeof(msg), "Exported session to: %s", out_path);
            tui_add_system_msg(app, msg);
        } else {
            snprintf(msg, sizeof(msg), "Failed to export session to: %s", out_path);
            tui_add_error_msg(app, msg);
        }
        return;
    }
    if (strcmp(line, "/copy") == 0 || strncmp(line, "/copy ", 6) == 0) {
        const char* mode = (line[5] == ' ') ? (line + 6) : "last";
        while (*mode == ' ') {
            mode++;
        }
        bool copy_code = false;
        if (!mode[0] || strcmp(mode, "last") == 0) {
            copy_code = false;
        } else if (strcmp(mode, "code") == 0) {
            copy_code = true;
        } else {
            tui_add_system_msg(app, "Usage: /copy [last|code]");
            return;
        }

        char*  last_reply = NULL;
        size_t rlen = 0;
        pthread_mutex_lock(&app->state_lock);
        for (size_t i = app->entry_count; i > 0; i--) {
            if (app->entries[i - 1].kind == ENTRY_ASSISTANT && app->entries[i - 1].text.data &&
                app->entries[i - 1].text.len > 0) {
                last_reply = strdup(app->entries[i - 1].text.data);
                rlen = app->entries[i - 1].text.len;
                break;
            }
        }
        pthread_mutex_unlock(&app->state_lock);

        char*  copied = NULL;
        size_t clen = 0;
        if (last_reply && rlen > 0) {
            if (!copy_code) {
                copied = last_reply;
                last_reply = NULL;
                clen = rlen;
            } else {
                const char* best_start = NULL;
                const char* best_end = NULL;
                const char* p = last_reply;
                const char* endp = last_reply + rlen;
                bool        in_fence = false;
                const char* cur_start = NULL;
                while (p < endp) {
                    const char* nl = (const char*)memchr(p, '\n', (size_t)(endp - p));
                    const char* line_end = nl ? nl : endp;
                    size_t      llen = (size_t)(line_end - p);
                    if (llen >= 3 && p[0] == '`' && p[1] == '`' && p[2] == '`') {
                        if (!in_fence) {
                            in_fence = true;
                            cur_start = nl ? (nl + 1) : endp;
                        } else {
                            in_fence = false;
                            best_start = cur_start;
                            best_end = p;
                        }
                    }
                    p = nl ? (nl + 1) : endp;
                }
                if (best_start && best_end && best_end >= best_start) {
                    clen = (size_t)(best_end - best_start);
                    while (clen > 0 && (best_start[clen - 1] == '\n' || best_start[clen - 1] == '\r')) {
                        clen--;
                    }
                    copied = (char*)malloc(clen + 1);
                    if (copied) {
                        memcpy(copied, best_start, clen);
                        copied[clen] = '\0';
                    }
                }
            }
        }
        free(last_reply);

        if (copied && clen > 0) {
            pico_cli_osc52_copy(copied, clen);
            const char* clip_cmd = NULL;
            if (getenv("WAYLAND_DISPLAY")) {
                clip_cmd = "command -v wl-copy >/dev/null 2>&1 && wl-copy";
            } else if (getenv("DISPLAY")) {
                clip_cmd = "if command -v xclip >/dev/null 2>&1; then xclip -selection clipboard; "
                           "elif command -v xsel >/dev/null 2>&1; then xsel --clipboard --input; "
                           "else false; fi";
            } else {
                clip_cmd = "command -v pbcopy >/dev/null 2>&1 && pbcopy";
            }
            bool sys_copied = false;
            if (clip_cmd) {
                FILE* cp = popen(clip_cmd, "w");
                if (cp) {
                    size_t w = fwrite(copied, 1, clen, cp);
                    if (pclose(cp) == 0 && w == clen) {
                        sys_copied = true;
                    }
                }
            }
            char msg[128];
            snprintf(msg,
                     sizeof(msg),
                     "Copied %s (%zu bytes) via OSC52%s.",
                     copy_code ? "last code block" : "last reply",
                     clen,
                     sys_copied ? " + system clipboard" : "");
            tui_add_system_msg(app, msg);
        } else if (copy_code && rlen > 0) {
            tui_add_system_msg(app, "No fenced code block found in last assistant reply.");
        } else {
            tui_add_system_msg(app, "No assistant reply to copy yet.");
        }
        free(copied);
        return;
    }
    if (strcmp(line, "/init") == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /init while a task is running.");
            return;
        }
        char agents_path[PATH_MAX + 32];
        pthread_mutex_lock(&app->state_lock);
        snprintf(agents_path, sizeof(agents_path), "%s/AGENTS.md", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        if (access(agents_path, F_OK) == 0) {
            tui_add_system_msg(app, "AGENTS.md already exists in workspace.");
        } else {
            FILE* fp = fopen(agents_path, "wb");
            if (fp) {
                fprintf(fp,
                        "# AGENTS.md\n\n"
                        "## Build & Test\n"
                        "- Describe build and verification commands here.\n\n"
                        "## Conventions\n"
                        "- Keep edits minimal, idiomatic, and verified.\n");
                fclose(fp);
                tui_add_system_msg(app, "Created starter AGENTS.md in workspace.");
                tui_refresh_git_summary(app);
            } else {
                tui_add_error_msg(app, "Failed to create AGENTS.md.");
            }
        }
        return;
    }
    if (strcmp(line, "/diff") == 0 || strncmp(line, "/diff ", 6) == 0) {
        char* br = NULL;
        char* st = NULL;
        char* df = NULL;
        char  ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);

        if (strncmp(line, "/diff ", 6) == 0 && line[6]) {
            char escaped[PATH_MAX * 2];
            char cmd[PATH_MAX * 2 + 64];
            if (!shell_escape_single_quoted(line + 6, escaped, sizeof(escaped))) {
                tui_add_error_msg(app, "Path too long for /diff.");
                return;
            }
            snprintf(cmd, sizeof(cmd), "git diff HEAD -- %s", escaped);
            coding_shell_result_t sres;
            coding_shell_run(ws_copy, NULL, cmd, AI_SANDBOX_READ_ONLY, false, 4000, NULL, NULL, NULL, &sres);
            df = sres.stdout_buf ? strdup(sres.stdout_buf) : strdup("");
            br = strdup(line + 6);
            coding_shell_result_free(&sres);
        } else {
            coding_get_git_diff(ws_copy, &br, &st, &df);
        }

        pthread_mutex_lock(&app->state_lock);
        if (st && st[0]) {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", st);
        }
        if (df && df[0]) {
            tui_add_entry_locked(app, ENTRY_DIFF, (br && br[0]) ? br : "git diff", df);
        } else {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Working tree is clean (no diff).");
        }
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        free(br);
        free(st);
        free(df);
        return;
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "Unknown command: %s (type /help)", line);
    tui_add_system_msg(app, msg);
}

static void
tui_submit_input(tui_app_t* app)
{
    const char* raw = app->input.data ? app->input.data : "";
    if (raw[0] == '\0') {
        return;
    }
    char* copy = tui_expand_paste_pills(app, raw);
    tui_clear_pasted_chunks(app);
    if (!copy) {
        return;
    }
    size_t len = strlen(copy);
    while (len > 0 && (copy[len - 1] == '\n' || copy[len - 1] == '\r' || copy[len - 1] == ' ')) {
        copy[--len] = '\0';
    }
    sb_clear(&app->input);
    app->cursor = 0;
    app->hist_pos = -1;
    sb_clear(&app->hist_draft);
    app->ctrl_c_warned = false;
    app->popup_dismissed = false;
    app->popup_sel = 0;

    if (len == 0) {
        free(copy);
        return;
    }
    tui_push_history(app, copy);
    if (strncmp(copy, "/prompts:", 9) == 0) {
        char  ws_copy[PATH_MAX];
        char  pname[128] = {0};
        char  perr[256] = {0};
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        char* expanded = coding_prompts_expand(
            ws_copy, copy, pname, sizeof(pname), perr, sizeof(perr));
        if (!expanded) {
            tui_add_error_msg(app, perr[0] ? perr : "Failed to expand prompt template.");
        } else {
            char note[192];
            snprintf(note, sizeof(note), "[prompt] /prompts:%s", pname);
            tui_add_system_msg(app, note);
            if (tui_is_running(app)) {
                if (app->queued_prompt.len > 0) {
                    sb_append(&app->queued_prompt, "\n");
                }
                sb_append(&app->queued_prompt, expanded);
                app->dirty = true;
            } else {
                tui_start_turn(app, expanded);
            }
            free(expanded);
        }
    } else if (copy[0] == '/') {
        tui_handle_slash(app, copy);
    } else if (copy[0] == '!') {
        const char* cmd = copy + 1;
        while (*cmd == ' ') {
            cmd++;
        }
        if (cmd[0]) {
            tui_start_shell(app, cmd);
        }
    } else if (tui_is_running(app)) {
        if (app->queued_prompt.len > 0) {
            sb_append(&app->queued_prompt, "\n");
        }
        sb_append(&app->queued_prompt, copy);
        app->dirty = true;
    } else {
        tui_start_turn(app, copy);
    }
    free(copy);
    app->dirty = true;
}

/* -------------------------------------------------------------------------- */
/* Rendering                                                                  */
/* -------------------------------------------------------------------------- */

static void
render_banner_card(vlines_t* vl, const tui_app_t* app, int max_cols)
{
    int inner = max_cols > 6 ? max_cols - 4 : 10;
    if (inner > 74) {
        inner = 74;
    }

    char title_line[160];
    snprintf(title_line, sizeof(title_line), " Welcome to pico-agent TUI ");
    int tw = utf8_display_width(title_line, strlen(title_line));
    if (tw > inner) {
        tw = inner;
    }
    sbuf_t top = {0};
    sb_append(&top, "╭─");
    int tprinted = sb_append_clipped(&top, title_line, inner);
    for (int k = tprinted; k < inner; k++) {
        sb_append(&top, "─");
    }
    sb_append(&top, "─╮");
    vl_push_wrapped(vl, "", ANSI_BOLD ANSI_CYAN, top.data ? top.data : "╭──╮", max_cols);
    sb_free(&top);

    char model_buf[256];
    snprintf(model_buf,
             sizeof(model_buf),
             "model: %s%s%s%s%s",
             app->provider[0] ? app->provider : "default",
             app->model[0] ? "/" : "",
             app->model[0] ? app->model : "",
             app->reasoning_effort[0] ? "  effort: " : "",
             app->reasoning_effort[0] ? app->reasoning_effort : "");

    char dir_buf[PATH_MAX + 160];
    if (app->git_branch[0]) {
        char dtag[24] = {0};
        if (app->git_dirty_count > 0) {
            snprintf(dtag, sizeof(dtag), "*%d", app->git_dirty_count);
        }
        snprintf(dir_buf, sizeof(dir_buf), "dir:   %s (git:%s%s)", app->workspace_root, app->git_branch, dtag);
    } else {
        snprintf(dir_buf, sizeof(dir_buf), "dir:   %s", app->workspace_root);
    }

    char mode_buf[256];
    snprintf(mode_buf,
             sizeof(mode_buf),
             "mode:  %s/%s · approval: %s · session: %s",
             ai_sandbox_mode_to_string(app->sandbox),
             tui_sandbox_backend_label(app),
             ai_approval_policy_to_string(app->approval),
             app->session_id);

    const char* rows_txt[4] = {
        model_buf,
        dir_buf,
        mode_buf,
        "tips:  Shift+Tab mode · @file · !cmd · /model · /review · Ctrl+G editor",
    };
    for (int r = 0; r < 4; r++) {
        sbuf_t ln = {0};
        sb_append(&ln, ANSI_CYAN "│ " ANSI_RESET);
        sb_append(&ln, r == 3 ? ANSI_DIM : ANSI_WHITE);
        int w = sb_append_clipped(&ln, rows_txt[r], inner);
        sb_append(&ln, ANSI_RESET);
        for (int sp = w; sp < inner; sp++) {
            sb_append_n(&ln, " ", 1);
        }
        sb_append(&ln, ANSI_CYAN " │" ANSI_RESET);
        vl_push_owned(vl, ln.data ? ln.data : strdup(""));
    }

    sbuf_t bot = {0};
    sb_append(&bot, "╰─");
    for (int k = 0; k < inner; k++) {
        sb_append(&bot, "─");
    }
    sb_append(&bot, "─╯");
    vl_push_wrapped(vl, "", ANSI_CYAN, bot.data ? bot.data : "╰──╯", max_cols);
    sb_free(&bot);
}

static void
render_diff_lines(vlines_t* vl, const char* title, const char* diff, int max_cols, bool expand)
{
    int added = 0;
    int removed = 0;
    if (diff && diff[0]) {
        const char* cp = diff;
        while (*cp) {
            const char* nl = strchr(cp, '\n');
            if (*cp == '+' && strncmp(cp, "+++", 3) != 0) {
                added++;
            } else if (*cp == '-' && strncmp(cp, "---", 3) != 0) {
                removed++;
            }
            if (!nl) {
                break;
            }
            cp = nl + 1;
        }
    }
    char hdr[224];
    snprintf(hdr,
             sizeof(hdr),
             "╭─ Diff: %s (+%d -%d)",
             title && title[0] ? title : "patch",
             added,
             removed);
    vl_push_wrapped(vl, "", ANSI_BOLD ANSI_CYAN, hdr, max_cols);
    if (!diff || !diff[0]) {
        vl_push_wrapped(vl, "", ANSI_DIM ANSI_CYAN, "╰─", max_cols);
        return;
    }
    int         line_count = 0;
    int         limit = expand ? 100000 : 35;
    const char* p = diff;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        if (line_count >= limit) {
            vl_push_wrapped(vl, "│ ", ANSI_DIM, "... (truncated — press Ctrl+O to expand)", max_cols);
            break;
        }
        char* line = (char*)malloc(len + 1);
        if (!line) {
            break;
        }
        memcpy(line, p, len);
        line[len] = '\0';
        const char* sty = ANSI_DIM;
        if (strncmp(line, "+++", 3) == 0 || strncmp(line, "---", 3) == 0 ||
            strncmp(line, "diff ", 5) == 0) {
            sty = ANSI_BOLD ANSI_WHITE;
        } else if (strncmp(line, "@@", 2) == 0) {
            sty = ANSI_CYAN;
        } else if (line[0] == '+') {
            sty = ANSI_GREEN;
        } else if (line[0] == '-') {
            sty = ANSI_RED;
        }
        vl_push_wrapped(vl, "│ ", sty, line, max_cols);
        free(line);
        line_count++;
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    vl_push_wrapped(vl, "", ANSI_DIM ANSI_CYAN, "╰─", max_cols);
}

static void
format_inline_md(const char* src, sbuf_t* out)
{
    size_t len = strlen(src);
    size_t i = 0;
    while (i < len) {
        if (src[i] == '`') {
            const char* close = strchr(src + i + 1, '`');
            if (close && close > src + i + 1) {
                sb_append(out, ANSI_CYAN);
                sb_append_n(out, src + i + 1, (size_t)(close - (src + i + 1)));
                sb_append(out, ANSI_RESET);
                i = (size_t)(close - src) + 1;
                continue;
            }
        }
        if (i + 1 < len && src[i] == '*' && src[i + 1] == '*') {
            const char* close = strstr(src + i + 2, "**");
            if (close && close > src + i + 2) {
                sb_append(out, ANSI_BOLD);
                sb_append_n(out, src + i + 2, (size_t)(close - (src + i + 2)));
                sb_append(out, ANSI_RESET);
                i = (size_t)(close - src) + 2;
                continue;
            }
        }
        if (i + 1 < len && src[i] == '~' && src[i + 1] == '~') {
            const char* close = strstr(src + i + 2, "~~");
            if (close && close > src + i + 2) {
                sb_append(out, "\x1b[9m");
                sb_append_n(out, src + i + 2, (size_t)(close - (src + i + 2)));
                sb_append(out, ANSI_RESET);
                i = (size_t)(close - src) + 2;
                continue;
            }
        }
        if (src[i] == '*' && i + 1 < len && !isspace((unsigned char)src[i + 1])) {
            const char* close = strchr(src + i + 1, '*');
            if (close && close > src + i + 1 && !isspace((unsigned char)close[-1])) {
                sb_append(out, "\x1b[3m");
                sb_append_n(out, src + i + 1, (size_t)(close - (src + i + 1)));
                sb_append(out, ANSI_RESET);
                i = (size_t)(close - src) + 1;
                continue;
            }
        }
        if (src[i] == '[') {
            const char* rb = strchr(src + i + 1, ']');
            if (rb && rb > src + i + 1 && rb[1] == '(') {
                const char* rp = strchr(rb + 2, ')');
                if (rp && rp > rb + 2) {
                    sb_append(out, ANSI_BOLD ANSI_CYAN);
                    sb_append_n(out, src + i + 1, (size_t)(rb - (src + i + 1)));
                    sb_append(out, ANSI_RESET ANSI_DIM " (");
                    sb_append_n(out, rb + 2, (size_t)(rp - (rb + 2)));
                    sb_append(out, ")" ANSI_RESET);
                    i = (size_t)(rp - src) + 1;
                    continue;
                }
            }
        }
        size_t next = utf8_next_char(src, len, i, NULL);
        sb_append_n(out, src + i, next - i);
        i = next;
    }
}

static bool
is_md_table_sep_line(const char* s, size_t len)
{
    bool saw_dash = false;
    bool saw_pipe = false;
    for (size_t i = 0; i < len; i++) {
        char ch = s[i];
        if (ch == '-') {
            saw_dash = true;
        } else if (ch == '|') {
            saw_pipe = true;
        } else if (ch != ':' && ch != ' ' && ch != '\t' && ch != '\r') {
            return false;
        }
    }
    return saw_dash && saw_pipe;
}

static int
split_md_table_row(const char* line, size_t len, char cells[12][160])
{
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ' || line[len - 1] == '\t')) {
        len--;
    }
    size_t pos = 0;
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) {
        pos++;
    }
    if (pos < len && line[pos] == '|') {
        pos++;
    }
    if (len > pos && line[len - 1] == '|') {
        len--;
    }
    int cols = 0;
    while (pos <= len && cols < 12) {
        const char* bar = memchr(line + pos, '|', len - pos);
        size_t      end = bar ? (size_t)(bar - line) : len;
        size_t      cs = pos;
        size_t      ce = end;
        while (cs < ce && isspace((unsigned char)line[cs])) {
            cs++;
        }
        while (ce > cs && isspace((unsigned char)line[ce - 1])) {
            ce--;
        }
        size_t clen = ce - cs;
        if (clen >= 160) {
            clen = 159;
        }
        memcpy(cells[cols], line + cs, clen);
        cells[cols][clen] = '\0';
        cols++;
        if (!bar) {
            break;
        }
        pos = end + 1;
    }
    return cols;
}

static size_t
render_md_table(vlines_t* vl, const char* start, int max_cols)
{
    /* Collect table lines: header, separator, data rows */
    char   rows_cells[64][12][160];
    int    row_count = 0;
    int    col_count = 0;
    int    col_w[12] = {0};
    size_t consumed = 0;
    const char* p = start;
    while (*p && row_count < 64) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        if (row_count == 1 && is_md_table_sep_line(p, len)) {
            /* skip separator syntax line */
            consumed = nl ? (size_t)((nl + 1) - start) : (size_t)((p + len) - start);
            if (!nl) {
                break;
            }
            p = nl + 1;
            continue;
        }
        if (row_count >= 2 && memchr(p, '|', len) == NULL) {
            break;
        }
        int nc = split_md_table_row(p, len, rows_cells[row_count]);
        if (nc == 0) {
            break;
        }
        if (nc > col_count) {
            col_count = nc;
        }
        for (int c = 0; c < nc; c++) {
            int w = utf8_display_width(rows_cells[row_count][c], strlen(rows_cells[row_count][c]));
            if (w > col_w[c]) {
                col_w[c] = w;
            }
        }
        row_count++;
        consumed = nl ? (size_t)((nl + 1) - start) : (size_t)((p + len) - start);
        if (!nl) {
            break;
        }
        p = nl + 1;
    }

    if (col_count == 0 || row_count == 0) {
        return 0;
    }

    int avail = max_cols - 4 - (col_count - 1) * 3;
    if (avail < col_count * 2) {
        avail = col_count * 2;
    }
    int total_w = 0;
    for (int c = 0; c < col_count; c++) {
        if (col_w[c] < 1) {
            col_w[c] = 1;
        }
        total_w += col_w[c];
    }
    while (total_w > avail) {
        int widest = 0;
        for (int c = 1; c < col_count; c++) {
            if (col_w[c] > col_w[widest]) {
                widest = c;
            }
        }
        if (col_w[widest] <= 2) {
            break;
        }
        col_w[widest]--;
        total_w--;
    }

    for (int r = 0; r < row_count; r++) {
        sbuf_t ln = {0};
        sb_append(&ln, r == 0 ? "  " ANSI_BOLD ANSI_CYAN : "  ");
        for (int c = 0; c < col_count; c++) {
            if (c > 0) {
                sb_append(&ln, ANSI_RESET ANSI_DIM " │ " ANSI_RESET);
                if (r == 0) {
                    sb_append(&ln, ANSI_BOLD ANSI_CYAN);
                }
            }
            const char* cell = (c < 12) ? rows_cells[r][c] : "";
            int         w = sb_append_clipped(&ln, cell, col_w[c]);
            for (int sp = w; sp < col_w[c]; sp++) {
                sb_append_n(&ln, " ", 1);
            }
        }
        sb_append(&ln, ANSI_RESET);
        vl_push_owned(vl, ln.data ? ln.data : strdup(""));
        if (r == 0) {
            sbuf_t sep = {0};
            sb_append(&sep, "  " ANSI_DIM);
            for (int c = 0; c < col_count; c++) {
                if (c > 0) {
                    sb_append(&sep, "─┼─");
                }
                for (int k = 0; k < col_w[c]; k++) {
                    sb_append(&sep, "─");
                }
            }
            sb_append(&sep, ANSI_RESET);
            vl_push_owned(vl, sep.data ? sep.data : strdup(""));
        }
    }
    return consumed;
}

static bool
is_code_keyword(const char* word, size_t len)
{
    static const char* const k_kw[] = {
        "if",     "else",      "for",    "while",   "do",     "switch",   "case",
        "default","break",     "continue","return", "struct", "union",    "enum",
        "typedef","sizeof",    "const",  "static",  "extern", "inline",   "volatile",
        "void",   "char",      "short",  "int",     "long",   "float",    "double",
        "bool",   "size_t",    "uint8_t","uint16_t","uint32_t","uint64_t","int64_t",
        "true",   "false",     "NULL",   "nullptr", "fn",     "let",      "mut",
        "pub",    "use",       "mod",    "impl",    "trait",  "match",    "def",
        "class",  "import",    "from",   "as",      "with",   "try",      "except",
        "finally","raise",     "yield",  "lambda",  "None",   "True",     "False",
        "function","var",      "async",  "await",   "export", "interface","type",
        "package","func",      "go",     "defer",   "chan",   "select",   "SELECT",
        "FROM",   "WHERE",     "INSERT", "UPDATE",  "DELETE", NULL,
    };
    for (int i = 0; k_kw[i]; i++) {
        if (strlen(k_kw[i]) == len && strncmp(word, k_kw[i], len) == 0) {
            return true;
        }
    }
    return false;
}

static bool
lang_uses_hash_comment(const char* lang)
{
    if (!lang || !lang[0]) {
        return false;
    }
    return strcmp(lang, "py") == 0 || strcmp(lang, "python") == 0 ||
           strcmp(lang, "sh") == 0 || strcmp(lang, "bash") == 0 ||
           strcmp(lang, "zsh") == 0 || strcmp(lang, "yaml") == 0 ||
           strcmp(lang, "yml") == 0 || strcmp(lang, "toml") == 0 ||
           strcmp(lang, "rb") == 0 || strcmp(lang, "ruby") == 0 ||
           strcmp(lang, "makefile") == 0 || strcmp(lang, "cmake") == 0;
}

static void
format_code_line(const char* line, const char* lang, sbuf_t* out)
{
    sbuf_t clean = {0};
    tui_sanitize_plain(line ? line : "", line ? strlen(line) : 0, &clean, false);
    const char* s = clean.data ? clean.data : "";
    size_t      len = clean.len;
    size_t      i = 0;
    bool        is_sql_lua = (lang && (strcmp(lang, "sql") == 0 || strcmp(lang, "lua") == 0));
    bool        hash_cmt = lang_uses_hash_comment(lang);
    bool        is_json = (lang && strcmp(lang, "json") == 0);

    while (i < len && (s[i] == ' ' || s[i] == '\t')) {
        sb_append_n(out, s + i, 1);
        i++;
    }
    if (i < len && s[i] == '#' && !hash_cmt) {
        size_t start = i++;
        while (i < len && (isalpha((unsigned char)s[i]) || s[i] == '_')) {
            i++;
        }
        sb_append(out, ANSI_MAGENTA);
        sb_append_n(out, s + start, i - start);
        sb_append(out, ANSI_RESET);
    }

    while (i < len) {
        char c = s[i];
        if ((c == '/' && i + 1 < len && s[i + 1] == '/') ||
            (c == '#' && hash_cmt) ||
            (is_sql_lua && c == '-' && i + 1 < len && s[i + 1] == '-')) {
            sb_append(out, ANSI_DIM ANSI_GREEN);
            sb_append_n(out, s + i, len - i);
            sb_append(out, ANSI_RESET);
            break;
        }
        if (c == '"' || c == '\'' || c == '`') {
            char   q = c;
            size_t start = i++;
            while (i < len) {
                if (s[i] == '\\' && i + 1 < len) {
                    i += 2;
                    continue;
                }
                if (s[i] == q) {
                    i++;
                    break;
                }
                i++;
            }
            bool key_col = false;
            if (is_json && q == '"') {
                size_t k = i;
                while (k < len && s[k] == ' ') {
                    k++;
                }
                if (k < len && s[k] == ':') {
                    key_col = true;
                }
            }
            sb_append(out, key_col ? ANSI_CYAN : ANSI_YELLOW);
            sb_append_n(out, s + start, i - start);
            sb_append(out, ANSI_RESET);
            continue;
        }
        if (isdigit((unsigned char)c)) {
            size_t start = i++;
            if (c == '0' && i < len && (s[i] == 'x' || s[i] == 'X')) {
                i++;
                while (i < len && isxdigit((unsigned char)s[i])) {
                    i++;
                }
            } else {
                while (i < len && (isdigit((unsigned char)s[i]) || s[i] == '.')) {
                    i++;
                }
            }
            sb_append(out, ANSI_MAGENTA);
            sb_append_n(out, s + start, i - start);
            sb_append(out, ANSI_RESET);
            continue;
        }
        if (isalpha((unsigned char)c) || c == '_') {
            size_t start = i++;
            while (i < len && (isalnum((unsigned char)s[i]) || s[i] == '_')) {
                i++;
            }
            if (is_code_keyword(s + start, i - start)) {
                sb_append(out, ANSI_BOLD ANSI_CYAN);
                sb_append_n(out, s + start, i - start);
                sb_append(out, ANSI_RESET);
            } else {
                sb_append(out, ANSI_WHITE);
                sb_append_n(out, s + start, i - start);
                sb_append(out, ANSI_RESET);
            }
            continue;
        }
        sb_append(out, ANSI_WHITE);
        sb_append_n(out, s + i, 1);
        sb_append(out, ANSI_RESET);
        i++;
    }
    sb_free(&clean);
}

static void
render_plan_lines(vlines_t* vl, const char* plan_json, int max_cols)
{
    csilk_json_t* parsed = (plan_json && plan_json[0]) ? csilk_json_parse(plan_json) : NULL;
    const char*   expl = (parsed && csilk_json_is_object(parsed))
                             ? csilk_json_get_string(parsed, "explanation")
                             : NULL;
    char hdr[192];
    if (expl && expl[0]) {
        snprintf(hdr, sizeof(hdr), "╭─ Plan · %.120s", expl);
    } else {
        snprintf(hdr, sizeof(hdr), "╭─ Plan");
    }
    vl_push_wrapped(vl, "  ", ANSI_BOLD ANSI_CYAN, hdr, max_cols);

    const csilk_json_t* arr = (parsed && csilk_json_is_object(parsed))
                                  ? csilk_json_get_array(parsed, "plan")
                                  : NULL;
    if (arr) {
        size_t n = csilk_json_array_size(arr);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* it = csilk_json_array_get(arr, i);
            const char*         step = it ? csilk_json_get_string(it, "step") : "";
            const char*         st = it ? csilk_json_get_string(it, "status") : "pending";
            if (st && strcmp(st, "completed") == 0) {
                vl_push_wrapped(vl, "  │ ✔ ", ANSI_GREEN, step ? step : "", max_cols);
            } else if (st && strcmp(st, "in_progress") == 0) {
                vl_push_wrapped(vl, "  │ ▶ ", ANSI_BOLD ANSI_CYAN, step ? step : "", max_cols);
            } else {
                vl_push_wrapped(vl, "  │ ○ ", ANSI_DIM, step ? step : "", max_cols);
            }
        }
    }
    vl_push_wrapped(vl, "  ", ANSI_DIM ANSI_CYAN, "╰─", max_cols);
    csilk_json_free(parsed);
}

static void
render_assistant_markdown(vlines_t* vl, const char* text, int max_cols)
{
    vl_push_wrapped(vl, "", ANSI_BOLD ANSI_GREEN, "◆ Agent", max_cols);
    if (!text || !text[0]) {
        return;
    }
    bool        in_code = false;
    bool        prev_blank = true;
    char        code_lang[32] = {0};
    const char* p = text;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        if (!in_code && nl && memchr(p, '|', len) != NULL) {
            const char* next_ln = nl + 1;
            const char* next_nl = strchr(next_ln, '\n');
            size_t      next_len = next_nl ? (size_t)(next_nl - next_ln) : strlen(next_ln);
            if (is_md_table_sep_line(next_ln, next_len)) {
                size_t used = render_md_table(vl, p, max_cols);
                if (used > 0) {
                    prev_blank = false;
                    p += used;
                    continue;
                }
            }
        }
        if (!in_code) {
            bool is_blank = true;
            for (size_t bi = 0; bi < len; bi++) {
                if (p[bi] != ' ' && p[bi] != '\t' && p[bi] != '\r') {
                    is_blank = false;
                    break;
                }
            }
            if (is_blank) {
                if (!prev_blank) {
                    vl_push_owned(vl, strdup(""));
                    prev_blank = true;
                }
                if (!nl) {
                    break;
                }
                p = nl + 1;
                continue;
            }
        }
        prev_blank = false;
        char* line = (char*)malloc(len + 1);
        if (!line) {
            break;
        }
        memcpy(line, p, len);
        line[len] = '\0';
        if (strncmp(line, "```", 3) == 0) {
            if (!in_code) {
                in_code = true;
                code_lang[0] = '\0';
                const char* lp = line + 3;
                while (*lp == ' ' || *lp == '\t') {
                    lp++;
                }
                size_t li = 0;
                while (*lp && !isspace((unsigned char)*lp) && li + 1 < sizeof(code_lang)) {
                    code_lang[li++] = (char)tolower((unsigned char)*lp++);
                }
                code_lang[li] = '\0';
                char hdr[96];
                snprintf(hdr, sizeof(hdr), "╭─ %.64s", code_lang[0] ? code_lang : "code");
                vl_push_wrapped(vl, "  ", ANSI_DIM ANSI_CYAN, hdr, max_cols);
            } else {
                in_code = false;
                code_lang[0] = '\0';
                vl_push_wrapped(vl, "  ", ANSI_DIM ANSI_CYAN, "╰─", max_cols);
            }
        } else if (in_code) {
            sbuf_t cstyled = {0};
            format_code_line(line, code_lang, &cstyled);
            vl_push_wrapped_styled(vl, "  │ ", ANSI_DIM ANSI_CYAN, cstyled.data ? cstyled.data : "", max_cols);
            sb_free(&cstyled);
        } else if (line[0] == '#') {
            vl_push_wrapped(vl, "  ", ANSI_BOLD ANSI_CYAN, line, max_cols);
        } else if ((strcmp(line, "---") == 0 || strcmp(line, "***") == 0 ||
                    strcmp(line, "___") == 0)) {
            int    rw = max_cols > 8 ? max_cols - 4 : 4;
            sbuf_t rule = {0};
            for (int r = 0; r < rw; r++) {
                sb_append(&rule, "─");
            }
            vl_push_wrapped(vl, "  ", ANSI_DIM, rule.data ? rule.data : "────", max_cols);
            sb_free(&rule);
        } else if (line[0] == '>' && (line[1] == ' ' || line[1] == '\0')) {
            sbuf_t styled = {0};
            format_inline_md(line[1] ? line + 2 : "", &styled);
            vl_push_wrapped_styled(vl, "  ▎ ", ANSI_DIM ANSI_CYAN, styled.data ? styled.data : "", max_cols);
            sb_free(&styled);
        } else if ((line[0] == '-' || line[0] == '*') && line[1] == ' ') {
            sbuf_t styled = {0};
            format_inline_md(line + 2, &styled);
            vl_push_wrapped_styled(vl, "  • ", ANSI_CYAN, styled.data ? styled.data : "", max_cols);
            sb_free(&styled);
        } else if (isdigit((unsigned char)line[0])) {
            size_t di = 0;
            while (isdigit((unsigned char)line[di]) && di < 6) {
                di++;
            }
            if (di > 0 && line[di] == '.' && line[di + 1] == ' ') {
                char pfx[16];
                snprintf(pfx, sizeof(pfx), "  %.*s. ", (int)di, line);
                sbuf_t styled = {0};
                format_inline_md(line + di + 2, &styled);
                vl_push_wrapped_styled(vl, pfx, ANSI_CYAN, styled.data ? styled.data : "", max_cols);
                sb_free(&styled);
            } else {
                sbuf_t styled = {0};
                format_inline_md(line, &styled);
                vl_push_wrapped_styled(vl, "  ", "", styled.data ? styled.data : "", max_cols);
                sb_free(&styled);
            }
        } else {
            sbuf_t styled = {0};
            format_inline_md(line, &styled);
            vl_push_wrapped_styled(vl, "  ", "", styled.data ? styled.data : "", max_cols);
            sb_free(&styled);
        }
        free(line);
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
}

typedef struct {
    size_t start;
    size_t end;
} comp_line_t;

static int
build_composer_lines(const char*  buf,
                     size_t       blen,
                     size_t       cur,
                     int          avail,
                     comp_line_t* lines,
                     int          max_lines,
                     int*         out_cur_line,
                     int*         out_cur_col)
{
    int count = 0;
    int cur_line = 0;
    int cur_col = 0;
    if (avail < 4) {
        avail = 4;
    }
    if (!buf || blen == 0) {
        lines[0] = (comp_line_t){0, 0};
        if (out_cur_line) {
            *out_cur_line = 0;
        }
        if (out_cur_col) {
            *out_cur_col = 0;
        }
        return 1;
    }

    size_t pos = 0;
    while (pos <= blen && count < max_lines) {
        size_t lstart = pos;
        int    col = 0;
        while (pos < blen) {
            if (buf[pos] == '\n') {
                break;
            }
            int    cw = 0;
            size_t next = utf8_next_char(buf, blen, pos, &cw);
            if (next <= pos) {
                break;
            }
            if (col > 0 && col + cw > avail) {
                break;
            }
            if (pos == cur) {
                cur_line = count;
                cur_col = col;
            }
            col += cw;
            pos = next;
        }
        if (pos == cur) {
            cur_line = count;
            cur_col = col;
        }
        lines[count++] = (comp_line_t){lstart, pos};
        if (pos >= blen) {
            break;
        }
        if (buf[pos] == '\n') {
            pos++;
            if (pos == blen && count < max_lines) {
                lines[count] = (comp_line_t){blen, blen};
                if (cur == blen) {
                    cur_line = count;
                    cur_col = 0;
                }
                count++;
                break;
            }
        }
    }
    if (count == 0) {
        lines[0] = (comp_line_t){0, 0};
        count = 1;
    }
    if (cur_line >= count) {
        cur_line = count - 1;
    }
    if (cur_col > avail) {
        cur_col = avail;
    }
    if (out_cur_line) {
        *out_cur_line = cur_line;
    }
    if (out_cur_col) {
        *out_cur_col = cur_col;
    }
    return count;
}

static void
tui_render_frame(tui_app_t* app)
{
    static const char* const k_spin[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

    pthread_mutex_lock(&app->state_lock);
    int                   rows = app->rows > 0 ? (app->rows < 4 ? 4 : app->rows) : 24;
    int                   cols = app->cols > 0 ? (app->cols < 16 ? 16 : app->cols) : 80;
    bool                  running = app->turn_running;
    bool                  shell_run = app->shell_mode;
    bool                  ap_pending = app->approval_pending;
    bool                  ap_fb_mode = app->approval_feedback_mode;
    int                   ap_btn = app->approval_btn_idx;
    ai_approval_request_t ap_req = app->approval_req;
    bool                  ui_pending = app->user_input_pending && !ap_pending;
    int                   ui_q_idx = app->ui_q_idx;
    int                   ui_q_cnt = app->ui_q_count;
    int                   ui_opt_sel = app->ui_opt_sel;
    bool                  ui_custom = app->ui_custom_mode;
    tui_ui_question_t     ui_q = (ui_pending && ui_q_idx >= 0 && ui_q_idx < 3)
                                     ? app->ui_questions[ui_q_idx]
                                     : (tui_ui_question_t){0};
    time_t                turn_start = app->turn_start_sec;
    int                   spin = app->spinner_idx;
    bool                  show_think = app->show_thinking;
    bool                  expand = app->expand_outputs;
    bool                  show_git = app->status_show_git;
    bool                  show_tokens = app->status_show_tokens;
    bool                  show_effort = app->status_show_effort;
    const char*           accent = tui_accent_color(app);

    const char* mode_name = (app->sandbox == AI_SANDBOX_READ_ONLY)
                                ? "PLAN"
                                : (app->approval == AI_APPROVAL_NEVER ? "AUTO" : "EDIT");
    const char* ws_base = strrchr(app->workspace_root, '/');
    const char* ws_disp = (ws_base && ws_base[1]) ? (ws_base + 1) : app->workspace_root;
    char        dirty_buf[24] = {0};
    if (show_git && app->git_dirty_count > 0) {
        snprintf(dirty_buf, sizeof(dirty_buf), "*%d", app->git_dirty_count);
    }
    char effort_hdr[32] = {0};
    if (show_effort && app->reasoning_effort[0] && strcmp(app->reasoning_effort, "auto") != 0) {
        snprintf(effort_hdr, sizeof(effort_hdr), "(%.10s)", app->reasoning_effort);
    }
    char header_left[512];
    snprintf(header_left,
             sizeof(header_left),
             " pico-agent TUI %.24s%s%.14s%s [%s][%s]%s%.20s%s",
             ws_disp,
             (show_git && app->git_branch[0]) ? " git:" : "",
             (show_git && app->git_branch[0]) ? app->git_branch : "",
             dirty_buf,
             ai_sandbox_mode_to_string(app->sandbox),
             ai_approval_policy_to_string(app->approval),
             app->model[0] ? " " : "",
             app->model[0] ? app->model : "",
             effort_hdr);

    char status_right[96];
    if (ap_pending) {
        snprintf(status_right, sizeof(status_right), " ⚠ APPROVAL ");
    } else if (ui_pending) {
        snprintf(status_right, sizeof(status_right), " ? INPUT ");
    } else if (running) {
        long elapsed = (long)(time(NULL) - turn_start);
        if (elapsed < 0) {
            elapsed = 0;
        }
        snprintf(status_right,
                 sizeof(status_right),
                 " %s %s %lds ",
                 k_spin[spin % 10],
                 shell_run ? "sh" : "run",
                 elapsed);
    } else {
        snprintf(status_right, sizeof(status_right), " ● %s ", mode_name);
    }

    int          hint_indices[TUI_MAX_POPUP_ITEMS];
    int          hint_count = 0;
    popup_kind_t pkind = tui_update_popup(app, hint_indices, &hint_count);

    /* Build approval overlay lines (strictly bounded to cols) */
    vlines_t ap_lines = {0};
    int      ap_fb_cursor_col = 1;
    if (ap_pending) {
        sbuf_t top_hdr = {0};
        sb_append(&top_hdr, "╭─ Approval Required ");
        int hw = utf8_display_width(top_hdr.data, top_hdr.len);
        for (int k = hw; k < cols - 1; k++) {
            sb_append(&top_hdr, "─");
        }
        sb_append(&top_hdr, "╮");
        vl_push_wrapped(&ap_lines, "", ANSI_BOLD ANSI_YELLOW, top_hdr.data ? top_hdr.data : "╭─ Approval╮", cols);
        sb_free(&top_hdr);
        char s1[384];
        snprintf(s1, sizeof(s1), "Tool: %s  Reason: %s", ap_req.tool_name, ap_req.reason);
        vl_push_wrapped(&ap_lines, "│ ", ANSI_YELLOW, s1, cols);
        if (ap_req.command[0]) {
            char sc[1100];
            snprintf(sc, sizeof(sc), "Command: %s", ap_req.command);
            vl_push_wrapped(&ap_lines, "│ ", ANSI_BOLD ANSI_WHITE, sc, cols);
        }
        if (ap_req.path[0]) {
            char sp[1100];
            snprintf(sp, sizeof(sp), "Path: %s", ap_req.path);
            vl_push_wrapped(&ap_lines, "│ ", ANSI_CYAN, sp, cols);
        }
        if (ap_req.diff_preview[0]) {
            const char* dp = ap_req.diff_preview;
            int         shown = 0;
            while (*dp && shown < 6) {
                const char* nl = strchr(dp, '\n');
                size_t      dl = nl ? (size_t)(nl - dp) : strlen(dp);
                char*       dline = (char*)malloc(dl + 1);
                if (!dline) {
                    break;
                }
                memcpy(dline, dp, dl);
                dline[dl] = '\0';
                const char* ds = dline[0] == '+' ? ANSI_GREEN : (dline[0] == '-' ? ANSI_RED : ANSI_DIM);
                vl_push_wrapped(&ap_lines, "│ ", ds, dline, cols);
                free(dline);
                shown++;
                if (!nl) {
                    break;
                }
                dp = nl + 1;
            }
        }
        if (ap_fb_mode) {
            const char* fbpfx = "│ Feedback (Enter send, Esc back): ";
            const char* fbtxt = app->feedback_input.data ? app->feedback_input.data : "";
            sbuf_t      fb_line = {0};
            sb_append(&fb_line, ANSI_BOLD ANSI_RED);
            int pcols = sb_append_clipped(&fb_line, fbpfx, cols);
            int tcols = sb_append_clipped(&fb_line, fbtxt, cols - pcols > 0 ? cols - pcols : 0);
            sb_append(&fb_line, ANSI_RESET);
            ap_fb_cursor_col = pcols + tcols + 1;
            if (ap_fb_cursor_col > cols) {
                ap_fb_cursor_col = cols;
            }
            vl_push_owned(&ap_lines, fb_line.data ? fb_line.data : strdup(""));
        } else {
            static const char* const k_btns[5] = {
                " [a] Allow once ",
                " [s] Session ",
                " [d] Deny ",
                " [f] Feedback ",
                " [p] Always ",
            };
            sbuf_t bar = {0};
            int    used = 0;
            for (int b = 0; b < 5; b++) {
                int bw = (int)strlen(k_btns[b]);
                if (b > 0 && used + 1 + bw > cols) {
                    break;
                }
                if (b > 0) {
                    sb_append_n(&bar, " ", 1);
                    used += 1;
                }
                if (ap_btn == b) {
                    sb_append(&bar, ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE);
                } else {
                    sb_append(&bar, ANSI_DIM);
                }
                int w = sb_append_clipped(&bar, k_btns[b], cols - used);
                sb_append(&bar, ANSI_RESET);
                used += w;
            }
            vl_push_owned(&ap_lines, bar.data ? bar.data : strdup(""));
        }
    } else if (app->modal_kind != MODAL_NONE) {
        int fidx[256];
        int fcnt = tui_modal_filtered_indices(app, fidx, 256);
        if (app->modal_sel >= fcnt) {
            app->modal_sel = fcnt > 0 ? fcnt - 1 : 0;
        }
        if (app->modal_sel < 0) {
            app->modal_sel = 0;
        }
        int max_vis = 8;
        if (app->modal_sel < app->modal_scroll) {
            app->modal_scroll = app->modal_sel;
        }
        if (app->modal_sel >= app->modal_scroll + max_vis) {
            app->modal_scroll = app->modal_sel - max_vis + 1;
        }
        if (app->modal_scroll < 0) {
            app->modal_scroll = 0;
        }

        sbuf_t top_hdr = {0};
        sb_printf(&top_hdr, "╭─ %s ", app->modal_title);
        int hw = utf8_display_width(top_hdr.data, top_hdr.len);
        for (int k = hw; k < cols - 1; k++) {
            sb_append(&top_hdr, "─");
        }
        sb_append(&top_hdr, "╮");
        vl_push_wrapped(&ap_lines, "", ANSI_BOLD ANSI_CYAN, top_hdr.data ? top_hdr.data : "╭─ Select╮", cols);
        sb_free(&top_hdr);

        if (app->modal_filterable) {
            sbuf_t fl = {0};
            sb_printf(&fl, "Filter: %s", app->modal_filter.data ? app->modal_filter.data : "");
            vl_push_wrapped(&ap_lines, "│ ", ANSI_WHITE, fl.data ? fl.data : "Filter:", cols);
            sb_free(&fl);
        }

        if (fcnt == 0) {
            vl_push_wrapped(&ap_lines, "│ ", ANSI_DIM, "(no matching items)", cols);
        } else {
            int end = app->modal_scroll + max_vis;
            if (end > fcnt) {
                end = fcnt;
            }
            for (int k = app->modal_scroll; k < end; k++) {
                const tui_modal_item_t* it = &app->modal_items[fidx[k]];
                bool                    selected = (k == app->modal_sel);
                sbuf_t                  row = {0};
                char                    prefix[8];
                snprintf(prefix, sizeof(prefix), "%s%s ", selected ? "›" : " ", it->active ? "*" : " ");
                sb_append(&row, selected ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_WHITE);
                sb_append(&row, "│ ");
                int w = sb_append_clipped(&row, prefix, cols - 2);
                w += sb_append_clipped(&row, it->label, cols - 2 - w > 0 ? cols - 2 - w : 0);
                if (it->desc[0] && w + 3 < cols - 2) {
                    if (!selected) {
                        sb_append(&row, ANSI_DIM);
                    }
                    w += sb_append_clipped(&row, "  ", cols - 2 - w);
                    w += sb_append_clipped(&row, it->desc, cols - 2 - w);
                }
                sb_append(&row, ANSI_RESET);
                vl_push_owned(&ap_lines, row.data ? row.data : strdup(""));
            }
        }

        sbuf_t bot = {0};
        sb_append(&bot, "╰─ ↑/↓ select · Enter confirm · Esc cancel ");
        int bw = utf8_display_width(bot.data, bot.len);
        for (int k = bw; k < cols - 1; k++) {
            sb_append(&bot, "─");
        }
        sb_append(&bot, "╯");
        vl_push_wrapped(&ap_lines, "", ANSI_DIM ANSI_CYAN, bot.data ? bot.data : "╰──╯", cols);
        sb_free(&bot);
    } else if (ui_pending) {
        sbuf_t top_hdr = {0};
        sb_printf(&top_hdr, "╭─ Question %d/%d: %.48s ", ui_q_idx + 1, ui_q_cnt > 0 ? ui_q_cnt : 1, ui_q.header);
        int hw = utf8_display_width(top_hdr.data, top_hdr.len);
        for (int k = hw; k < cols - 1; k++) {
            sb_append(&top_hdr, "─");
        }
        sb_append(&top_hdr, "╮");
        vl_push_wrapped(&ap_lines, "", accent, top_hdr.data ? top_hdr.data : "╭─ Question╮", cols);
        sb_free(&top_hdr);
        vl_push_wrapped(&ap_lines, "│ ", ANSI_BOLD ANSI_WHITE, ui_q.question, cols);
        for (int oi = 0; oi < ui_q.opt_count; oi++) {
            bool   sel = (!ui_custom && oi == ui_opt_sel);
            sbuf_t row = {0};
            sb_append(&row, sel ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_WHITE);
            sb_printf(&row, "│ %s [%d] %s", sel ? "▸" : " ", oi + 1, ui_q.opt_labels[oi]);
            if (ui_q.opt_descs[oi][0]) {
                sb_printf(&row, " — %s", ui_q.opt_descs[oi]);
            }
            sb_append(&row, ANSI_RESET);
            vl_push_owned(&ap_lines, row.data ? row.data : strdup(""));
        }
        {
            bool   sel = (ui_custom || ui_opt_sel == ui_q.opt_count);
            sbuf_t row = {0};
            sb_append(&row, sel ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_DIM);
            sb_printf(&row, "│ %s [Other] Type a custom answer", sel ? "▸" : " ");
            sb_append(&row, ANSI_RESET);
            vl_push_owned(&ap_lines, row.data ? row.data : strdup(""));
        }
        sbuf_t bot = {0};
        sb_append(&bot, ui_custom ? "╰─ Type answer · Enter submit · Esc back " : "╰─ ↑/↓ or 1-6 select · Enter confirm · Esc cancel ");
        int bw = utf8_display_width(bot.data, bot.len);
        for (int k = bw; k < cols - 1; k++) {
            sb_append(&bot, "─");
        }
        sb_append(&bot, "╯");
        vl_push_wrapped(&ap_lines, "", ANSI_DIM, bot.data ? bot.data : "╰──╯", cols);
        sb_free(&bot);
    }

    /* Composer lines calculation */
    char        prompt_pfx[32];
    const char* comp_text = app->input.data ? app->input.data : "";
    size_t      comp_len = app->input.len;
    size_t      comp_cur = app->cursor <= app->input.len ? app->cursor : app->input.len;
    if (ap_pending && ap_fb_mode) {
        snprintf(prompt_pfx, sizeof(prompt_pfx), "feedback> ");
        comp_text = app->feedback_input.data ? app->feedback_input.data : "";
        comp_len = app->feedback_input.len;
        comp_cur = app->feedback_input.len;
    } else if (ap_pending) {
        snprintf(prompt_pfx, sizeof(prompt_pfx), "approval> ");
        comp_text = "";
        comp_len = 0;
        comp_cur = 0;
    } else if (ui_pending && ui_custom) {
        snprintf(prompt_pfx, sizeof(prompt_pfx), "answer> ");
        comp_text = app->ui_custom_input.data ? app->ui_custom_input.data : "";
        comp_len = app->ui_custom_input.len;
        comp_cur = app->ui_custom_input.len;
    } else if (ui_pending) {
        snprintf(prompt_pfx, sizeof(prompt_pfx), "select> ");
        comp_text = "";
        comp_len = 0;
        comp_cur = 0;
    } else {
        snprintf(prompt_pfx, sizeof(prompt_pfx), "[%s] pico> ", mode_name);
    }
    int pfx_w = (int)strlen(prompt_pfx);
    if (pfx_w > cols - 4) {
        pfx_w = cols > 4 ? cols - 4 : 0;
    }
    int comp_avail = cols - pfx_w - 1;
    if (comp_avail < 4) {
        comp_avail = 4;
    }
    comp_line_t clines[128];
    int         cur_cline = 0;
    int         cur_ccol = 0;
    int         total_clines = build_composer_lines(
        comp_text,
        comp_len,
        comp_cur,
        comp_avail,
        clines,
        128,
        &cur_cline,
        &cur_ccol);

    /* Strict exact row budget:
     * header_rows(2) + view_rows + ap_vis + hint_vis + comp_sep(1) + vis_clines + footer(1) == rows */
    int header_rows = rows >= 2 ? 2 : rows;
    int footer_rows = rows >= 3 ? 1 : 0;
    int comp_sep_rows = rows >= 4 ? 1 : 0;
    int avail_body = rows - header_rows - footer_rows - comp_sep_rows;
    if (avail_body < 0) {
        avail_body = 0;
    }

    int vis_clines = total_clines > TUI_MAX_COMPOSER_ROW ? TUI_MAX_COMPOSER_ROW : total_clines;
    if (vis_clines < 1) {
        vis_clines = 1;
    }
    if (avail_body <= 1) {
        vis_clines = avail_body;
    } else if (vis_clines > avail_body - 1) {
        vis_clines = avail_body - 1;
    }
    int comp_scroll = 0;
    if (vis_clines > 0) {
        if (cur_cline >= vis_clines) {
            comp_scroll = cur_cline - vis_clines + 1;
        }
        if (comp_scroll + vis_clines > total_clines) {
            comp_scroll = total_clines - vis_clines;
        }
        if (comp_scroll < 0) {
            comp_scroll = 0;
        }
    }

    int rem_for_view_and_overlays = avail_body - vis_clines;
    int status_vis = (running && !ap_pending && app->modal_kind == MODAL_NONE &&
                      rem_for_view_and_overlays >= 2)
                         ? 1
                         : 0;
    rem_for_view_and_overlays -= status_vis;
    int queued_vis = ((app->queued_prompt.len > 0 || app->steer_prompt.len > 0) && !ap_pending &&
                      !ui_pending && app->modal_kind == MODAL_NONE &&
                      rem_for_view_and_overlays >= 2)
                         ? 1
                         : 0;
    rem_for_view_and_overlays -= queued_vis;
    int min_view = rem_for_view_and_overlays >= 1 ? 1 : 0;
    int max_overlay = rem_for_view_and_overlays - min_view;
    int ap_vis = (int)ap_lines.count;
    if (ap_vis > max_overlay) {
        ap_vis = max_overlay;
    }
    int hint_vis = hint_count;
    if (ap_vis + hint_vis > max_overlay) {
        hint_vis = max_overlay - ap_vis;
        if (hint_vis < 0) {
            hint_vis = 0;
        }
    }
    int view_rows = rem_for_view_and_overlays - ap_vis - hint_vis;
    if (view_rows < 0) {
        view_rows = 0;
    }

    /* Build transcript virtual lines */
    vlines_t vl = {0};
    for (size_t i = 0; i < app->entry_count; i++) {
        tui_entry_t* e = &app->entries[i];
        e->render_line_start = (int)vl.count;
        if (!expand && tui_is_exploration_tool_entry(e)) {
            size_t j = i + 1;
            while (j < app->entry_count && tui_is_exploration_tool_entry(&app->entries[j])) {
                app->entries[j].render_line_start = (int)vl.count;
                j++;
            }
            if (j - i >= 2) {
                size_t  reads = 0;
                size_t  lists = 0;
                size_t  searches = 0;
                int64_t total_ms = 0;
                for (size_t k = i; k < j; k++) {
                    const tui_entry_t* ke = &app->entries[k];
                    if (strcmp(ke->title, "read_file") == 0) {
                        reads++;
                    } else if (strcmp(ke->title, "list_dir") == 0) {
                        lists++;
                    } else {
                        searches++;
                    }
                    if (ke->elapsed_ms > 0) {
                        total_ms += ke->elapsed_ms;
                    }
                }
                char   sum[256];
                size_t pos = 0;
                pos += (size_t)snprintf(sum + pos, sizeof(sum) - pos, "✓ Explored ");
                bool need_comma = false;
                if (reads > 0 && pos < sizeof(sum)) {
                    pos += (size_t)snprintf(
                        sum + pos, sizeof(sum) - pos, "%zu %s", reads, reads == 1 ? "read" : "reads");
                    need_comma = true;
                }
                if (lists > 0 && pos < sizeof(sum)) {
                    pos += (size_t)snprintf(sum + pos,
                                            sizeof(sum) - pos,
                                            "%s%zu %s",
                                            need_comma ? ", " : "",
                                            lists,
                                            lists == 1 ? "list" : "lists");
                    need_comma = true;
                }
                if (searches > 0 && pos < sizeof(sum)) {
                    pos += (size_t)snprintf(sum + pos,
                                            sizeof(sum) - pos,
                                            "%s%zu %s",
                                            need_comma ? ", " : "",
                                            searches,
                                            searches == 1 ? "search" : "searches");
                }
                if (total_ms > 0 && pos < sizeof(sum)) {
                    if (total_ms < 1000) {
                        pos += (size_t)snprintf(
                            sum + pos, sizeof(sum) - pos, " (%lldms)", (long long)total_ms);
                    } else {
                        pos += (size_t)snprintf(
                            sum + pos, sizeof(sum) - pos, " (%.1fs)", (double)total_ms / 1000.0);
                    }
                }
                if (pos < sizeof(sum)) {
                    snprintf(sum + pos, sizeof(sum) - pos, " — Ctrl+O expand");
                }
                vl_push_wrapped(&vl, "  ", ANSI_DIM, sum, cols);
                i = j - 1;
                continue;
            }
        }
        switch (e->kind) {
        case ENTRY_BANNER:
            render_banner_card(&vl, app, cols);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_USER:
            vl_push_wrapped(&vl, "› ", ANSI_BOLD ANSI_CYAN, e->text.data ? e->text.data : "", cols);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_ASSISTANT:
            render_assistant_markdown(&vl, e->text.data ? e->text.data : "", cols);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_THINKING:
            if (show_think && e->text.data && e->text.len > 0) {
                vl_push_wrapped(&vl, "  · thinking: ", ANSI_DIM, e->text.data, cols);
            }
            break;
        case ENTRY_TOOL: {
            char dur[32] = {0};
            if (e->done && e->elapsed_ms >= 0) {
                if (e->elapsed_ms < 1000) {
                    snprintf(dur, sizeof(dur), " (%lldms)", (long long)e->elapsed_ms);
                } else {
                    snprintf(dur, sizeof(dur), " (%.1fs)", (double)e->elapsed_ms / 1000.0);
                }
            }
            char head[800];
            snprintf(head,
                     sizeof(head),
                     "%s %s %s%s",
                     e->done ? (e->is_err ? "✗" : "✓") : "⟳",
                     e->title,
                     e->args,
                     dur);
            vl_push_wrapped(&vl,
                            "  ",
                            e->is_err ? ANSI_RED : (e->done ? ANSI_GREEN : ANSI_YELLOW),
                            head,
                            cols);
            if (e->output.data && e->output.len > 0 && (expand || e->is_err || !e->done)) {
                const char* op = e->output.data;
                size_t      olen = e->output.len;
                int         max_tail = expand ? 100000 : (e->is_err ? 8 : 4);
                int         nl_seen = 0;
                size_t      tail_start = olen;
                while (tail_start > 0) {
                    tail_start--;
                    if (op[tail_start] == '\n') {
                        nl_seen++;
                        if (nl_seen >= max_tail + 1) {
                            tail_start++;
                            break;
                        }
                    }
                }
                if (tail_start > 0) {
                    vl_push_wrapped(&vl, "    │ ", ANSI_DIM, "... (earlier output hidden — Ctrl+O expand)", cols);
                }
                vl_push_wrapped(&vl, "    │ ", ANSI_DIM, op + tail_start, cols);
            }
            if (e->done && e->text.data && e->text.len > 0 && (expand || e->is_err)) {
                vl_push_wrapped(&vl, "    → ", e->is_err ? ANSI_RED : ANSI_DIM, e->text.data, cols);
            }
            break;
        }
        case ENTRY_DIFF:
            render_diff_lines(&vl, e->title, e->text.data ? e->text.data : "", cols, expand);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_PLAN:
            render_plan_lines(&vl, e->text.data ? e->text.data : "", cols);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_COMPACT: {
            char hdr[220];
            snprintf(hdr,
                     sizeof(hdr),
                     "──── ✦ %s ────",
                     e->title[0] ? e->title : "Context compacted");
            vl_push_wrapped(&vl, "  ", ANSI_CYAN, hdr, cols);
            if (expand && e->text.data && e->text.len > 0) {
                vl_push_wrapped(&vl, "  │ ", ANSI_DIM, e->text.data, cols);
            }
            vl_push_owned(&vl, strdup(""));
            break;
        }
        case ENTRY_ERROR:
            vl_push_wrapped(&vl, "✗ ", ANSI_BOLD ANSI_RED, e->text.data ? e->text.data : "", cols);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_SYSTEM:
        default:
            vl_push_wrapped(&vl, "  ", ANSI_DIM, e->text.data ? e->text.data : "", cols);
            break;
        }
    }

    int total_lines = (int)vl.count;
    int max_scroll = total_lines > view_rows ? (total_lines - view_rows) : 0;
    if (app->scroll_target_entry >= 0 && (size_t)app->scroll_target_entry < app->entry_count) {
        int target_line = app->entries[app->scroll_target_entry].render_line_start;
        int desired_start = target_line > 2 ? target_line - 2 : 0;
        if (desired_start > max_scroll) {
            desired_start = max_scroll;
        }
        app->scroll_offset = max_scroll - desired_start;
        app->scroll_target_entry = -1;
    } else if (app->scroll_offset > 0 && app->last_total_lines > 0 && total_lines > app->last_total_lines) {
        app->scroll_offset += (total_lines - app->last_total_lines);
    }
    app->last_total_lines = total_lines;
    if (app->scroll_offset > max_scroll) {
        app->scroll_offset = max_scroll;
    }
    if (app->scroll_offset < 0) {
        app->scroll_offset = 0;
    }
    app->last_max_scroll = max_scroll;
    int start_line = max_scroll - app->scroll_offset;

    sbuf_t frame = {0};
    sb_append(&frame, ANSI_SYNC_BEGIN ANSI_HIDE_CURSOR ANSI_HOME);
    int cur_row = 1;

    /* Row 1: Header bar (clear-first row positioning prevents xenl last-column erasure) */
    if (header_rows >= 1 && cur_row <= rows) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        sb_append(&frame, ANSI_BG_HEADER ANSI_BOLD ANSI_WHITE);
        int right_w = utf8_display_width(status_right, strlen(status_right));
        if (right_w > cols) {
            right_w = cols;
        }
        int max_left = cols - right_w;
        int printed_w = (max_left > 0) ? sb_append_clipped(&frame, header_left, max_left) : 0;
        for (int pad = printed_w; pad < cols - right_w; pad++) {
            sb_append_n(&frame, " ", 1);
        }
        if (ap_pending) {
            sb_append(&frame, ANSI_YELLOW);
        } else if (running) {
            sb_append(&frame, ANSI_CYAN);
        } else if (app->sandbox == AI_SANDBOX_READ_ONLY) {
            sb_append(&frame, ANSI_BLUE);
        } else if (app->approval == AI_APPROVAL_NEVER) {
            sb_append(&frame, ANSI_MAGENTA);
        } else {
            sb_append(&frame, ANSI_GREEN);
        }
        if (right_w > 0) {
            sb_append_clipped(&frame, status_right, right_w);
        }
        sb_append(&frame, ANSI_RESET);
    }

    /* Row 2: Separator */
    if (header_rows >= 2 && cur_row <= rows) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        sb_append(&frame, ANSI_DIM);
        for (int i = 0; i < cols; i++) {
            sb_append(&frame, "─");
        }
        sb_append(&frame, ANSI_RESET);
    }

    /* Transcript viewport rows */
    if (app->scroll_offset == 0) {
        app->find_status[0] = '\0';
    }
    for (int r = 0; r < view_rows && cur_row <= rows; r++) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        int idx = start_line + r;
        if (r == view_rows - 1 && app->scroll_offset > 0) {
            char scmsg[320];
            if (app->find_status[0]) {
                snprintf(scmsg,
                         sizeof(scmsg),
                         "  %s [scrolled ↑ %d/%d — End to follow]",
                         app->find_status,
                         app->scroll_offset,
                         max_scroll);
            } else {
                snprintf(scmsg,
                         sizeof(scmsg),
                         "  [scrolled ↑ %d/%d lines — Wheel/PgDn/End to follow]",
                         app->scroll_offset,
                         max_scroll);
            }
            sb_append(&frame, ANSI_YELLOW);
            sb_append_clipped(&frame, scmsg, cols);
            sb_append(&frame, ANSI_RESET);
        } else if (idx >= 0 && idx < total_lines) {
            sb_append(&frame, vl.items[idx].text ? vl.items[idx].text : "");
        }
    }

    /* Approval overlay rows (keep top header & bottom action/feedback bar visible when tight) */
    int ap_fb_row = -1;
    for (int i = 0; i < ap_vis && cur_row <= rows; i++) {
        size_t src_idx = (size_t)i;
        if (ap_vis < (int)ap_lines.count && i == ap_vis - 1) {
            src_idx = ap_lines.count - 1;
        }
        if (ap_fb_mode && src_idx == ap_lines.count - 1) {
            ap_fb_row = cur_row;
        }
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        sb_append(&frame, ap_lines.items[src_idx].text ? ap_lines.items[src_idx].text : "");
    }

    /* Autocomplete popup rows */
    for (int i = 0; i < hint_vis && cur_row <= rows; i++) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        bool selected = (i == app->popup_sel);
        if (pkind == POPUP_SLASH) {
            const slash_cmd_t* sc = &k_slash_cmds[hint_indices[i]];
            char               row_plain[256];
            snprintf(row_plain, sizeof(row_plain), "  %-12s %s", sc->cmd, sc->desc);
            sb_append(&frame, selected ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_BG_HINT ANSI_CYAN);
            sb_append_clipped(&frame, row_plain, cols);
            sb_append(&frame, ANSI_RESET);
        } else if (pkind == POPUP_AT_FILE && i < app->at_cache_count) {
            char row_plain[512];
            snprintf(row_plain, sizeof(row_plain), "  @%s", app->at_cache_items[i]);
            sb_append(&frame, selected ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_BG_HINT ANSI_CYAN);
            sb_append_clipped(&frame, row_plain, cols);
            sb_append(&frame, ANSI_RESET);
        } else if (pkind == POPUP_SKILL && i < app->skill_cache_count) {
            char row_plain[320];
            snprintf(row_plain, sizeof(row_plain), "  $%-16s %s", app->skill_cache_names[i], app->skill_cache_descs[i]);
            sb_append(&frame, selected ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_BG_HINT ANSI_CYAN);
            sb_append_clipped(&frame, row_plain, cols);
            sb_append(&frame, ANSI_RESET);
        } else if (pkind == POPUP_PROMPT && i < app->skill_cache_count) {
            char row_plain[320];
            snprintf(row_plain, sizeof(row_plain), "  /prompts:%-14s %s", app->skill_cache_names[i], app->skill_cache_descs[i]);
            sb_append(&frame, selected ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_BG_HINT ANSI_CYAN);
            sb_append_clipped(&frame, row_plain, cols);
            sb_append(&frame, ANSI_RESET);
        }
    }

    /* Live working status row above composer */
    if (status_vis && cur_row <= rows) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        long elapsed = (long)(time(NULL) - turn_start);
        if (elapsed < 0) {
            elapsed = 0;
        }
        char sline[320];
        if (app->active_plan_summary[0]) {
            snprintf(sline,
                     sizeof(sline),
                     "  %s %s · %.96s (%lds · esc to interrupt)",
                     k_spin[spin % 10],
                     app->active_status_text[0] ? app->active_status_text : "Working",
                     app->active_plan_summary,
                     elapsed);
        } else {
            snprintf(sline,
                     sizeof(sline),
                     "  %s %s (%lds · esc to interrupt)",
                     k_spin[spin % 10],
                     app->active_status_text[0] ? app->active_status_text : "Working",
                     elapsed);
        }
        sb_append(&frame, ANSI_CYAN);
        sb_append_clipped(&frame, sline, cols);
        sb_append(&frame, ANSI_RESET);
    }

    /* Queued follow-up / steer prompt banner */
    if (queued_vis && cur_row <= rows) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        sbuf_t qsan = {0};
        char   qline[320];
        if (app->steer_prompt.len > 0) {
            tui_sanitize_plain(app->steer_prompt.data ? app->steer_prompt.data : "",
                               app->steer_prompt.len,
                               &qsan,
                               false);
            snprintf(qline,
                     sizeof(qline),
                     "  ⚡ Steer queued: %.180s (applies at next tool boundary)",
                     qsan.data ? qsan.data : "");
        } else {
            tui_sanitize_plain(app->queued_prompt.data ? app->queued_prompt.data : "",
                               app->queued_prompt.len,
                               &qsan,
                               false);
            snprintf(qline,
                     sizeof(qline),
                     "  ↳ Queued: %.180s (Alt+↑ edit · Esc clear)",
                     qsan.data ? qsan.data : "");
        }
        sb_free(&qsan);
        sb_append(&frame, ANSI_YELLOW);
        sb_append_clipped(&frame, qline, cols);
        sb_append(&frame, ANSI_RESET);
    }

    /* Composer separator */
    if (comp_sep_rows && cur_row <= rows) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        sb_append(&frame, ANSI_DIM);
        for (int i = 0; i < cols; i++) {
            sb_append(&frame, "─");
        }
        sb_append(&frame, ANSI_RESET);
    }

    /* Composer prompt lines (tabs expanded identically to build_composer_lines) */
    int         first_comp_row = cur_row;
    const char* inp_buf = comp_text;
    for (int r = 0; r < vis_clines && cur_row <= rows; r++) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        int         li = comp_scroll + r;
        const char* pcolor = (ap_pending || ui_pending)
                                 ? ANSI_YELLOW
                                 : (app->sandbox == AI_SANDBOX_READ_ONLY
                                        ? ANSI_BLUE
                                        : (app->approval == AI_APPROVAL_NEVER ? ANSI_MAGENTA : accent));
        if (r == 0) {
            sb_printf(&frame, ANSI_BOLD "%s", pcolor);
            sb_append_clipped(&frame, prompt_pfx, pfx_w);
            sb_append(&frame, ANSI_RESET);
        } else {
            for (int sp = 0; sp < pfx_w; sp++) {
                sb_append_n(&frame, " ", 1);
            }
        }
        if (li >= 0 && li < total_clines) {
            if (r == 0 && total_clines == 1 && comp_len == 0 && !ap_pending && !ui_pending && !running) {
                sb_append(&frame, ANSI_DIM);
                sb_append_clipped(&frame, "Ask anything · @file · $skill · !cmd · /help", comp_avail);
                sb_append(&frame, ANSI_RESET);
            } else {
                sbuf_t seg = {0};
                tui_sanitize_plain(inp_buf + clines[li].start,
                                   clines[li].end - clines[li].start,
                                   &seg,
                                   false);
                if (seg.data) {
                    sb_append_clipped(&frame, seg.data, comp_avail);
                }
                sb_free(&seg);
            }
        }
    }

    /* Footer (strictly clipped to cols - 1 so bottom-right cell never auto-scrolls) */
    if (footer_rows && cur_row <= rows) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        size_t est_tok = coding_compact_estimate_history_tokens(app->history);
        size_t ctx_tok = coding_compact_effective_context_tokens(est_tok, app->last_prompt_tokens);
        long   ctx_win = (long)coding_compact_resolve_context_window_for_model(
            app->context_window, app->model);
        int    ctx_pct = (int)((ctx_tok * 100) / (size_t)ctx_win);
        if (ctx_pct > 100) {
            ctx_pct = 100;
        }
        char img_badge[32] = {0};
        if (app->pending_image_count > 0) {
            snprintf(img_badge, sizeof(img_badge), " [img:%u]", (unsigned)app->pending_image_count);
        }
        char footer[280];
        if (app->ctrl_c_warned) {
            snprintf(footer, sizeof(footer), " Press Ctrl+C again or Ctrl+D to exit");
        } else if (ap_pending) {
            snprintf(footer, sizeof(footer), " a/1: once  s/2: session  d/3: deny  f/4: feedback  p/5: always");
        } else if (ui_pending) {
            snprintf(footer, sizeof(footer), " ↑/↓ select  1-6 pick  Enter confirm  Esc cancel");
        } else if (!running && app->last_turn_failed) {
            snprintf(footer,
                     sizeof(footer),
                     " Model call failed — /retry or Alt+R to retry  |  Shift+Tab mode  Ctrl+O %s  ctx %d%%%s",
                     expand ? "collapse" : "expand",
                     ctx_pct,
                     img_badge);
        } else if (show_tokens && (app->session_total_tokens > 0 || app->session_tool_calls > 0)) {
            snprintf(footer,
                     sizeof(footer),
                     " Shift+Tab mode  Ctrl+O %s  Ctrl+C %s  | %d tools · %d tok · ctx %d%% · $%.4f%s",
                     expand ? "collapse" : "expand",
                     running ? "cancel" : "quit",
                     app->session_tool_calls,
                     app->session_total_tokens,
                     ctx_pct,
                     app->session_cost,
                     img_badge);
        } else {
            snprintf(footer,
                     sizeof(footer),
                     " /help  Shift+Tab mode  @file  $skill  !cmd  Ctrl+O %s  Ctrl+D exit  | ctx %d%%%s",
                     expand ? "collapse" : "expand",
                     ctx_pct,
                     img_badge);
        }
        sb_append(&frame,
                  (!running && !ap_pending && !ui_pending && !app->ctrl_c_warned && app->last_turn_failed)
                      ? ANSI_YELLOW
                      : ((ctx_pct >= 90) ? ANSI_RED : (ctx_pct >= 75 ? ANSI_YELLOW : ANSI_DIM)));
        sb_append_clipped(&frame, footer, cols > 1 ? cols - 1 : 1);
        sb_append(&frame, ANSI_RESET);
    }

    /* Position cursor inside composer or approval feedback box */
    int cursor_row = first_comp_row + (cur_cline - comp_scroll);
    int cursor_col = pfx_w + cur_ccol + 1;
    if (cursor_row < 1) {
        cursor_row = 1;
    }
    if (cursor_row > rows) {
        cursor_row = rows;
    }
    if (cursor_col > cols) {
        cursor_col = cols;
    }
    if (!ap_pending && vis_clines > 0) {
        sb_printf(&frame, "\x1b[%d;%dH%s", cursor_row, cursor_col, ANSI_SHOW_CURSOR);
    } else if (ap_fb_mode && ap_fb_row >= 1 && ap_fb_row <= rows) {
        sb_printf(&frame, "\x1b[%d;%dH%s", ap_fb_row, ap_fb_cursor_col, ANSI_SHOW_CURSOR);
    }
    sb_append(&frame, ANSI_SYNC_END);

    app->dirty = false;
    pthread_mutex_unlock(&app->state_lock);

    if (frame.data && frame.len > 0) {
        size_t off = 0;
        while (off < frame.len) {
            ssize_t w = write(STDOUT_FILENO, frame.data + off, frame.len - off);
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            off += (size_t)w;
        }
    }

    sb_free(&frame);
    vl_free(&vl);
    vl_free(&ap_lines);
}

/* -------------------------------------------------------------------------- */
/* Input editing & escape sequence handling                                   */
/* -------------------------------------------------------------------------- */

static void
tui_insert_bytes(tui_app_t* app, const char* bytes, size_t n)
{
    if (n == 0) {
        return;
    }
    sb_reserve(&app->input, n);
    if (app->input.len + n + 1 > app->input.cap) {
        return;
    }
    if (app->cursor < app->input.len) {
        memmove(app->input.data + app->cursor + n,
                app->input.data + app->cursor,
                app->input.len - app->cursor);
    }
    memcpy(app->input.data + app->cursor, bytes, n);
    app->input.len += n;
    app->cursor += n;
    app->input.data[app->input.len] = '\0';
    app->ctrl_c_warned = false;
    app->popup_dismissed = false;
    app->dirty = true;
}

static void
tui_delete_prev_char(tui_app_t* app)
{
    if (app->cursor == 0 || !app->input.data) {
        return;
    }
    size_t prev = utf8_prev_char(app->input.data, app->cursor);
    memmove(app->input.data + prev, app->input.data + app->cursor, app->input.len - app->cursor + 1);
    app->input.len -= (app->cursor - prev);
    app->cursor = prev;
    app->popup_dismissed = false;
    app->dirty = true;
}

static void
tui_delete_curr_char(tui_app_t* app)
{
    if (!app->input.data || app->cursor >= app->input.len) {
        return;
    }
    size_t next = utf8_next_char(app->input.data, app->input.len, app->cursor, NULL);
    memmove(app->input.data + app->cursor, app->input.data + next, app->input.len - next + 1);
    app->input.len -= (next - app->cursor);
    app->dirty = true;
}

static void
tui_resolve_approval(tui_app_t* app, ai_approval_decision_t dec, const char* feedback)
{
    pthread_mutex_lock(&app->state_lock);
    if (app->approval_pending) {
        app->approval_decision = dec;
        snprintf(app->approval_feedback,
                 sizeof(app->approval_feedback),
                 "%s",
                 feedback ? feedback : "");
        app->approval_resolved = true;
        app->approval_feedback_mode = false;
        pthread_cond_broadcast(&app->approval_cond);
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
}

static void
tui_scroll_by(tui_app_t* app, int delta)
{
    pthread_mutex_lock(&app->state_lock);
    app->scroll_offset += delta;
    if (app->scroll_offset < 0) {
        app->scroll_offset = 0;
    }
    if (app->scroll_offset > app->last_max_scroll) {
        app->scroll_offset = app->last_max_scroll;
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
}

static void
tui_history_move(tui_app_t* app, int dir)
{
    if (app->hist_count == 0) {
        return;
    }
    if (dir < 0) {
        if (app->hist_pos == -1) {
            sb_clear(&app->hist_draft);
            if (app->input.data) {
                sb_append(&app->hist_draft, app->input.data);
            }
            app->hist_pos = app->hist_count - 1;
        } else if (app->hist_pos > 0) {
            app->hist_pos--;
        }
        sb_clear(&app->input);
        sb_append(&app->input, app->input_hist[app->hist_pos]);
        app->cursor = app->input.len;
    } else {
        if (app->hist_pos == -1) {
            return;
        }
        if (app->hist_pos + 1 < app->hist_count) {
            app->hist_pos++;
            sb_clear(&app->input);
            sb_append(&app->input, app->input_hist[app->hist_pos]);
        } else {
            app->hist_pos = -1;
            sb_clear(&app->input);
            if (app->hist_draft.data) {
                sb_append(&app->input, app->hist_draft.data);
            }
        }
        app->cursor = app->input.len;
    }
    app->popup_dismissed = false;
    app->dirty = true;
}

static bool
tui_move_cursor_vertical(tui_app_t* app, int dir)
{
    if (!app->input.data || memchr(app->input.data, '\n', app->input.len) == NULL) {
        return false;
    }
    const char* s = app->input.data;
    size_t      len = app->input.len;
    size_t      cur = app->cursor <= len ? app->cursor : len;

    size_t lstart = cur;
    while (lstart > 0 && s[lstart - 1] != '\n') {
        lstart--;
    }
    int target_col = utf8_display_width(s + lstart, cur - lstart);

    size_t tgt_start = 0;
    size_t tgt_end = 0;
    if (dir < 0) {
        if (lstart == 0) {
            return false;
        }
        tgt_end = lstart - 1;
        tgt_start = tgt_end;
        while (tgt_start > 0 && s[tgt_start - 1] != '\n') {
            tgt_start--;
        }
    } else {
        const char* nl = strchr(s + cur, '\n');
        if (!nl) {
            return false;
        }
        tgt_start = (size_t)(nl - s) + 1;
        const char* next_nl = strchr(s + tgt_start, '\n');
        tgt_end = next_nl ? (size_t)(next_nl - s) : len;
    }

    size_t pos = tgt_start;
    int    col = 0;
    while (pos < tgt_end) {
        int    cw = 0;
        size_t next = utf8_next_char(s, tgt_end, pos, &cw);
        if (next <= pos || col + cw > target_col) {
            break;
        }
        col += cw;
        pos = next;
    }
    app->cursor = pos;
    app->dirty = true;
    return true;
}

static void
tui_accept_popup(tui_app_t* app)
{
    int          indices[TUI_MAX_POPUP_ITEMS];
    int          cnt = 0;
    popup_kind_t pk = tui_update_popup(app, indices, &cnt);
    if (pk == POPUP_SLASH && cnt > 0) {
        int sel = (app->popup_sel >= 0 && app->popup_sel < cnt) ? app->popup_sel : 0;
        sb_clear(&app->input);
        sb_append(&app->input, k_slash_cmds[indices[sel]].cmd);
        app->cursor = app->input.len;
        app->dirty = true;
    } else if (pk == POPUP_AT_FILE && cnt > 0) {
        size_t tok_start = 0;
        size_t tok_end = 0;
        if (tui_detect_at_token(app, &tok_start, &tok_end, NULL, 0)) {
            int         sel = (app->popup_sel >= 0 && app->popup_sel < cnt) ? app->popup_sel : 0;
            const char* rel = app->at_cache_items[sel];
            sbuf_t      next = {0};
            sb_append_n(&next, app->input.data, tok_start);
            sb_append(&next, "@");
            sb_append(&next, rel);
            sb_append(&next, " ");
            size_t new_cur = next.len;
            if (tok_end < app->input.len) {
                sb_append_n(&next, app->input.data + tok_end, app->input.len - tok_end);
            }
            sb_free(&app->input);
            app->input = next;
            app->cursor = new_cur;
            app->popup_sel = 0;
            app->dirty = true;
        }
    } else if (pk == POPUP_SKILL && cnt > 0) {
        size_t tok_start = 0;
        size_t tok_end = 0;
        if (tui_detect_dollar_token(app, &tok_start, &tok_end, NULL, 0)) {
            int         sel = (app->popup_sel >= 0 && app->popup_sel < cnt) ? app->popup_sel : 0;
            const char* name = app->skill_cache_names[sel];
            sbuf_t      next = {0};
            sb_append_n(&next, app->input.data, tok_start);
            sb_append(&next, "$");
            sb_append(&next, name);
            sb_append(&next, " ");
            size_t new_cur = next.len;
            if (tok_end < app->input.len) {
                sb_append_n(&next, app->input.data + tok_end, app->input.len - tok_end);
            }
            sb_free(&app->input);
            app->input = next;
            app->cursor = new_cur;
            app->popup_sel = 0;
            app->dirty = true;
        }
    } else if (pk == POPUP_PROMPT && cnt > 0) {
        int         sel = (app->popup_sel >= 0 && app->popup_sel < cnt) ? app->popup_sel : 0;
        const char* name = app->skill_cache_names[sel];
        sb_clear(&app->input);
        sb_printf(&app->input, "/prompts:%s ", name);
        app->cursor = app->input.len;
        app->popup_sel = 0;
        app->dirty = true;
    }
}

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
    EV_CTRL_W,
    EV_CTRL_Z,
    EV_ALT_M,
    EV_ALT_R,
    EV_ALT_V,
    EV_MOUSE_WHEEL_UP,
    EV_MOUSE_WHEEL_DOWN,
    EV_MOUSE_OTHER,
    EV_PASTE_START,
    EV_PASTE_END,
    EV_UNKNOWN_SEQ
} tui_ev_kind_t;

typedef struct {
    tui_ev_kind_t kind;
    char          utf8[8];
    size_t        utf8_len;
} tui_event_t;

static int
utf8_expected_len(unsigned char lead)
{
    if (lead < 0x80) {
        return 1;
    }
    if ((lead & 0xE0) == 0xC0) {
        return 2;
    }
    if ((lead & 0xF0) == 0xE0) {
        return 3;
    }
    if ((lead & 0xF8) == 0xF0) {
        return 4;
    }
    return 1;
}

static bool
is_prefix_of(const char* buf, size_t len, const char* target)
{
    size_t tlen = strlen(target);
    return len > 0 && len < tlen && memcmp(buf, target, len) == 0;
}

static int64_t
elapsed_ms_since(const struct timespec* since)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)(now.tv_sec - since->tv_sec) * 1000 +
           (int64_t)(now.tv_nsec - since->tv_nsec) / 1000000;
}

/* Decode one event from buf[0..len).
 * Returns bytes consumed (>0), or 0 if more bytes are needed. */
static size_t
tui_decode_one_event(tui_app_t* app, const char* buf, size_t len, tui_event_t* ev, bool flush_esc)
{
    memset(ev, 0, sizeof(*ev));
    if (len == 0) {
        return 0;
    }

    /* Bracketed paste mode: only recognize \x1b[201~ as exit marker */
    if (app->in_paste) {
        static const char k_end_paste[] = "\x1b[201~";
        unsigned char     c = (unsigned char)buf[0];
        if (c == '\x1b') {
            if (len >= 6 && memcmp(buf, k_end_paste, 6) == 0) {
                ev->kind = EV_PASTE_END;
                return 6;
            }
            if (is_prefix_of(buf, len, k_end_paste) && !flush_esc) {
                return 0;
            }
            /* Not end-of-paste; consume stray escape byte */
            ev->kind = EV_UNKNOWN_SEQ;
            return 1;
        }
        if (c == '\r') {
            ev->kind = EV_NEWLINE;
            return (len >= 2 && buf[1] == '\n') ? 2 : 1;
        }
        if (c == '\n') {
            ev->kind = EV_NEWLINE;
            return 1;
        }
        if (c == '\t') {
            ev->kind = EV_CHAR;
            memcpy(ev->utf8, "    ", 4);
            ev->utf8_len = 4;
            return 1;
        }
        if (c < 0x20 || c == 0x7f) {
            ev->kind = EV_UNKNOWN_SEQ;
            return 1;
        }
        if (c < 0x80) {
            ev->kind = EV_CHAR;
            ev->utf8[0] = (char)c;
            ev->utf8_len = 1;
            return 1;
        }
        int need = utf8_expected_len(c);
        if (len < (size_t)need) {
            for (size_t k = 1; k < len; k++) {
                if (((unsigned char)buf[k] & 0xC0) != 0x80) {
                    ev->kind = EV_UNKNOWN_SEQ;
                    return 1;
                }
            }
            if (!flush_esc) {
                return 0;
            }
            ev->kind = EV_UNKNOWN_SEQ;
            return 1;
        }
        ev->kind = EV_CHAR;
        ev->utf8_len = (size_t)need <= sizeof(ev->utf8) - 1 ? (size_t)need : 1;
        memcpy(ev->utf8, buf, ev->utf8_len);
        return ev->utf8_len;
    }

    unsigned char c = (unsigned char)buf[0];

    /* Escape sequences */
    if (c == '\x1b') {
        if (len == 1) {
            if (flush_esc) {
                ev->kind = EV_ESC;
                return 1;
            }
            return 0;
        }
        if (buf[1] == '\x1b') {
            if (len == 2 && !flush_esc) {
                return 0;
            }
            if (len >= 3 && buf[2] == '[') {
                if (len < 4 && !flush_esc) {
                    return 0;
                }
                if (len >= 4 && buf[3] == 'A') {
                    ev->kind = EV_ALT_UP;
                    return 4;
                }
                if (len >= 4 && buf[3] == 'B') {
                    ev->kind = EV_ALT_DOWN;
                    return 4;
                }
            }
            ev->kind = EV_ESC;
            return 1;
        }
        if (buf[1] == '\r' || buf[1] == '\n') {
            ev->kind = EV_NEWLINE;
            return 2;
        }
        if (buf[1] == 'b' || buf[1] == 'B') {
            ev->kind = EV_WORD_LEFT;
            return 2;
        }
        if (buf[1] == 'f' || buf[1] == 'F') {
            ev->kind = EV_WORD_RIGHT;
            return 2;
        }
        if (buf[1] == 'd' || buf[1] == 'D') {
            ev->kind = EV_DELETE_WORD_RIGHT;
            return 2;
        }
        if (buf[1] == 'm' || buf[1] == 'M') {
            ev->kind = EV_ALT_M;
            return 2;
        }
        if (buf[1] == 'r' || buf[1] == 'R') {
            ev->kind = EV_ALT_R;
            return 2;
        }
        if (buf[1] == 'v' || buf[1] == 'V') {
            ev->kind = EV_ALT_V;
            return 2;
        }
        if (buf[1] == 0x7f || buf[1] == 0x08) {
            ev->kind = EV_DELETE_WORD_LEFT;
            return 2;
        }
        if (buf[1] == '[') {
            /* Check bracketed paste markers first */
            if (len >= 6 && memcmp(buf, "\x1b[200~", 6) == 0) {
                ev->kind = EV_PASTE_START;
                return 6;
            }
            if (len >= 6 && memcmp(buf, "\x1b[201~", 6) == 0) {
                ev->kind = EV_PASTE_END;
                return 6;
            }
            if (!flush_esc &&
                (is_prefix_of(buf, len, "\x1b[200~") || is_prefix_of(buf, len, "\x1b[201~"))) {
                return 0;
            }
            /* SGR mouse: \x1b[<btn;x;y(M|m) */
            if (len >= 3 && buf[2] == '<') {
                size_t j = 3;
                while (j < len && buf[j] != 'M' && buf[j] != 'm' && j < TUI_MAX_SEQ_LEN) {
                    j++;
                }
                if (j >= len && len < TUI_MAX_SEQ_LEN && !flush_esc) {
                    return 0;
                }
                if (j < len && (buf[j] == 'M' || buf[j] == 'm')) {
                    int    btn = 0;
                    size_t k = 3;
                    while (k < j && isdigit((unsigned char)buf[k])) {
                        btn = btn * 10 + (buf[k] - '0');
                        k++;
                    }
                    if ((btn & 64) != 0 && (btn & 3) == 0) {
                        ev->kind = EV_MOUSE_WHEEL_UP;
                    } else if ((btn & 64) != 0 && (btn & 3) == 1) {
                        ev->kind = EV_MOUSE_WHEEL_DOWN;
                    } else {
                        ev->kind = EV_MOUSE_OTHER;
                    }
                    return j + 1;
                }
                ev->kind = EV_UNKNOWN_SEQ;
                return j < len ? j + 1 : len;
            }
            /* Legacy X10 mouse: \x1b[M <cb> <cx> <cy> */
            if (len >= 3 && buf[2] == 'M') {
                if (len < 6 && !flush_esc) {
                    return 0;
                }
                if (len >= 6) {
                    int cb = (unsigned char)buf[3] - 32;
                    if ((cb & 64) != 0 && (cb & 3) == 0) {
                        ev->kind = EV_MOUSE_WHEEL_UP;
                    } else if ((cb & 64) != 0 && (cb & 3) == 1) {
                        ev->kind = EV_MOUSE_WHEEL_DOWN;
                    } else {
                        ev->kind = EV_MOUSE_OTHER;
                    }
                    return 6;
                }
                ev->kind = EV_UNKNOWN_SEQ;
                return len;
            }
            /* General CSI sequence: \x1b[ params final(0x40..0x7e) */
            size_t j = 2;
            while (j < len && ((unsigned char)buf[j] < 0x40 || (unsigned char)buf[j] > 0x7e) &&
                   j < TUI_MAX_SEQ_LEN) {
                j++;
            }
            if (j >= len && len < TUI_MAX_SEQ_LEN && !flush_esc) {
                return 0;
            }
            if (j < len && (unsigned char)buf[j] >= 0x40 && (unsigned char)buf[j] <= 0x7e) {
                char   seq[32];
                size_t slen = j - 2;
                if (slen >= sizeof(seq)) {
                    slen = sizeof(seq) - 1;
                }
                memcpy(seq, buf + 2, slen);
                seq[slen] = '\0';
                char final = buf[j];

                if (final == 'Z' && slen == 0) {
                    ev->kind = EV_SHIFT_TAB;
                } else if ((final == 'u' && strcmp(seq, "13;2") == 0) ||
                           (final == '~' && strcmp(seq, "27;2;13") == 0)) {
                    ev->kind = EV_NEWLINE;
                } else if (final == 'A' && slen == 0) {
                    ev->kind = EV_UP;
                } else if (final == 'B' && slen == 0) {
                    ev->kind = EV_DOWN;
                } else if (final == 'C' && slen == 0) {
                    ev->kind = EV_RIGHT;
                } else if (final == 'D' && slen == 0) {
                    ev->kind = EV_LEFT;
                } else if (final == 'C' && (strstr(seq, ";5") != NULL || strstr(seq, ";3") != NULL)) {
                    ev->kind = EV_WORD_RIGHT;
                } else if (final == 'D' && (strstr(seq, ";5") != NULL || strstr(seq, ";3") != NULL)) {
                    ev->kind = EV_WORD_LEFT;
                } else if (final == 'A' && strstr(seq, ";3") != NULL) {
                    ev->kind = EV_ALT_UP;
                } else if (final == 'B' && strstr(seq, ";3") != NULL) {
                    ev->kind = EV_ALT_DOWN;
                } else if (final == 'A' && (strstr(seq, ";2") != NULL || strstr(seq, ";5") != NULL)) {
                    ev->kind = EV_SCROLL_UP_LINE;
                } else if (final == 'B' && (strstr(seq, ";2") != NULL || strstr(seq, ";5") != NULL)) {
                    ev->kind = EV_SCROLL_DOWN_LINE;
                } else if (final == 'H') {
                    ev->kind = EV_HOME;
                } else if (final == 'F') {
                    ev->kind = EV_END;
                } else if (final == '~') {
                    int num = atoi(seq);
                    if (num == 3) {
                        ev->kind = EV_DELETE;
                    } else if (num == 5) {
                        ev->kind = EV_PGUP;
                    } else if (num == 6) {
                        ev->kind = EV_PGDN;
                    } else if (num == 1 || num == 7) {
                        ev->kind = EV_HOME;
                    } else if (num == 4 || num == 8) {
                        ev->kind = EV_END;
                    } else {
                        ev->kind = EV_UNKNOWN_SEQ;
                    }
                } else {
                    ev->kind = EV_UNKNOWN_SEQ;
                }
                return j + 1;
            }
            ev->kind = EV_UNKNOWN_SEQ;
            return j < len ? j + 1 : len;
        }
        if (buf[1] == 'O') {
            if (len < 3) {
                return flush_esc ? len : 0;
            }
            if (buf[2] == 'H') {
                ev->kind = EV_HOME;
            } else if (buf[2] == 'F') {
                ev->kind = EV_END;
            } else if (buf[2] == 'A') {
                ev->kind = EV_UP;
            } else if (buf[2] == 'B') {
                ev->kind = EV_DOWN;
            } else if (buf[2] == 'C') {
                ev->kind = EV_RIGHT;
            } else if (buf[2] == 'D') {
                ev->kind = EV_LEFT;
            } else {
                ev->kind = EV_UNKNOWN_SEQ;
            }
            return 3;
        }
        ev->kind = EV_UNKNOWN_SEQ;
        return 2;
    }

    if (c == '\n') {
        ev->kind = EV_NEWLINE;
        return 1;
    }
    if (c == '\r') {
        ev->kind = EV_ENTER;
        return 1;
    }
    if (c == '\t') {
        ev->kind = EV_TAB;
        return 1;
    }
    if (c == 0x7f || c == 0x08) {
        ev->kind = EV_BACKSPACE;
        return 1;
    }
    if (c == 0x01) {
        ev->kind = EV_CTRL_A;
        return 1;
    }
    if (c == 0x02) {
        ev->kind = EV_CTRL_B;
        return 1;
    }
    if (c == 0x03) {
        ev->kind = EV_CTRL_C;
        return 1;
    }
    if (c == 0x04) {
        ev->kind = EV_CTRL_D;
        return 1;
    }
    if (c == 0x05) {
        ev->kind = EV_CTRL_E;
        return 1;
    }
    if (c == 0x06) {
        ev->kind = EV_CTRL_F;
        return 1;
    }
    if (c == 0x07) {
        ev->kind = EV_CTRL_G;
        return 1;
    }
    if (c == 0x0b) {
        ev->kind = EV_CTRL_K;
        return 1;
    }
    if (c == 0x0c) {
        ev->kind = EV_CTRL_L;
        return 1;
    }
    if (c == 0x0e) {
        ev->kind = EV_CTRL_N;
        return 1;
    }
    if (c == 0x0f) {
        ev->kind = EV_CTRL_O;
        return 1;
    }
    if (c == 0x10) {
        ev->kind = EV_CTRL_P;
        return 1;
    }
    if (c == 0x12) {
        ev->kind = EV_CTRL_R;
        return 1;
    }
    if (c == 0x14) {
        ev->kind = EV_CTRL_T;
        return 1;
    }
    if (c == 0x15) {
        ev->kind = EV_CTRL_U;
        return 1;
    }
    if (c == 0x17) {
        ev->kind = EV_CTRL_W;
        return 1;
    }
    if (c == 0x1a) {
        ev->kind = EV_CTRL_Z;
        return 1;
    }
    if (c < 0x20) {
        ev->kind = EV_UNKNOWN_SEQ;
        return 1;
    }
    if (c < 0x80) {
        ev->kind = EV_CHAR;
        ev->utf8[0] = (char)c;
        ev->utf8_len = 1;
        return 1;
    }

    /* Multi-byte UTF-8 */
    int need = utf8_expected_len(c);
    if (len < (size_t)need) {
        for (size_t k = 1; k < len; k++) {
            if (((unsigned char)buf[k] & 0xC0) != 0x80) {
                ev->kind = EV_UNKNOWN_SEQ;
                return 1;
            }
        }
        if (!flush_esc) {
            return 0;
        }
        ev->kind = EV_UNKNOWN_SEQ;
        return 1;
    }
    for (int k = 1; k < need; k++) {
        if (((unsigned char)buf[k] & 0xC0) != 0x80) {
            ev->kind = EV_UNKNOWN_SEQ;
            return 1;
        }
    }
    ev->kind = EV_CHAR;
    ev->utf8_len = (size_t)need;
    memcpy(ev->utf8, buf, ev->utf8_len);
    return ev->utf8_len;
}

static bool
is_word_sep(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '/' || c == '.' ||
           c == '-' || c == '_' || c == ':' || c == ',' || c == ';';
}

static void
tui_move_word_left(tui_app_t* app)
{
    if (!app->input.data || app->cursor == 0) {
        return;
    }
    size_t p = app->cursor;
    while (p > 0 && is_word_sep((unsigned char)app->input.data[p - 1])) {
        p = utf8_prev_char(app->input.data, p);
    }
    while (p > 0 && !is_word_sep((unsigned char)app->input.data[p - 1])) {
        p = utf8_prev_char(app->input.data, p);
    }
    app->cursor = p;
    app->dirty = true;
}

static void
tui_move_word_right(tui_app_t* app)
{
    if (!app->input.data || app->cursor >= app->input.len) {
        return;
    }
    size_t p = app->cursor;
    while (p < app->input.len && is_word_sep((unsigned char)app->input.data[p])) {
        p = utf8_next_char(app->input.data, app->input.len, p, NULL);
    }
    while (p < app->input.len && !is_word_sep((unsigned char)app->input.data[p])) {
        p = utf8_next_char(app->input.data, app->input.len, p, NULL);
    }
    app->cursor = p;
    app->dirty = true;
}

static void
tui_delete_next_word(tui_app_t* app)
{
    if (!app->input.data || app->cursor >= app->input.len) {
        return;
    }
    size_t p = app->cursor;
    while (p < app->input.len && is_word_sep((unsigned char)app->input.data[p])) {
        p = utf8_next_char(app->input.data, app->input.len, p, NULL);
    }
    while (p < app->input.len && !is_word_sep((unsigned char)app->input.data[p])) {
        p = utf8_next_char(app->input.data, app->input.len, p, NULL);
    }
    memmove(app->input.data + app->cursor,
            app->input.data + p,
            app->input.len - p + 1);
    app->input.len -= (p - app->cursor);
    app->dirty = true;
}

static void
tui_enter_raw_screen(bool enable_mouse_scroll)
{
    struct termios raw = g_orig_termios;
    raw.c_iflag &= ~(unsigned long)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    raw.c_oflag &= ~(unsigned long)OPOST;
    raw.c_lflag &= ~(unsigned long)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    raw.c_cflag &= ~(unsigned long)(CSIZE | PARENB);
    raw.c_cflag |= CS8;
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;

    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == 0) {
        g_term_raw_active = 1;
        int saved_err = dup(STDERR_FILENO);
        if (saved_err >= 0) {
            int ffl = fcntl(saved_err, F_GETFD, 0);
            if (ffl >= 0) {
                (void)fcntl(saved_err, F_SETFD, ffl | FD_CLOEXEC);
            }
            int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
            if (devnull >= 0) {
                if (dup2(devnull, STDERR_FILENO) == 0) {
                    g_orig_stderr_fd = saved_err;
                } else {
                    close(saved_err);
                }
                close(devnull);
            } else {
                close(saved_err);
            }
        }
        const char* enter = enable_mouse_scroll
                                ? "\x1b[?1049h\x1b[?1000h\x1b[?1006h\x1b[?2004h"
                                : "\x1b[?1049h\x1b[?2004h\x1b[?1007h";
        ssize_t     r = write(STDOUT_FILENO, enter, strlen(enter));
        (void)r;
    }
}

static void tui_update_winsize(tui_app_t* app);

static void
tui_open_external_editor(tui_app_t* app)
{
    if (tui_is_running(app)) {
        tui_add_system_msg(app, "Wait for active task to finish before opening editor.");
        return;
    }
    const char* editor = getenv("VISUAL");
    if (!editor || !editor[0]) {
        editor = getenv("EDITOR");
    }
    if (!editor || !editor[0]) {
        editor = "vi";
    }

    char tmp_path[] = "/tmp/pico-compose-XXXXXX";
    int  fd = mkstemp(tmp_path);
    if (fd < 0) {
        tui_add_error_msg(app, "Failed to create temporary file for editor.");
        return;
    }
    if (app->input.data && app->input.len > 0) {
        size_t off = 0;
        while (off < app->input.len) {
            ssize_t w = write(fd, app->input.data + off, app->input.len - off);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) {
                    continue;
                }
                break;
            }
            off += (size_t)w;
        }
    }
    close(fd);

    tui_restore_terminal();

    char cmd[PATH_MAX + 512];
    char esc_path[PATH_MAX * 2];
    if (shell_escape_single_quoted(tmp_path, esc_path, sizeof(esc_path))) {
        snprintf(cmd, sizeof(cmd), "%s %s", editor, esc_path);
        pid_t pid = fork();
        if (pid == 0) {
            execl("/bin/sh", "sh", "-c", cmd, (char*)NULL);
            _exit(127);
        }
        if (pid > 0) {
            int st = 0;
            while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
            }
        }
    }

    tui_enter_raw_screen(app->mouse_scroll_enabled);
    tui_update_winsize(app);

    FILE* fp = fopen(tmp_path, "rb");
    if (fp) {
        char   rbuf[65536];
        size_t n = fread(rbuf, 1, sizeof(rbuf) - 1, fp);
        fclose(fp);
        while (n > 0 && (rbuf[n - 1] == '\n' || rbuf[n - 1] == '\r')) {
            n--;
        }
        rbuf[n] = '\0';
        sb_clear(&app->input);
        if (n > 0) {
            sb_append_n(&app->input, rbuf, n);
        }
        app->cursor = app->input.len;
        app->popup_dismissed = false;
    }
    unlink(tmp_path);
    app->dirty = true;
}

static void
tui_suspend_to_shell(tui_app_t* app)
{
    if (tui_is_running(app)) {
        tui_add_system_msg(app, "Wait for active task to finish before suspending (Ctrl+Z).");
        return;
    }
    tui_restore_terminal();
    raise(SIGSTOP);
    g_cont_flag = 0;
    tui_enter_raw_screen(app->mouse_scroll_enabled);
    tui_update_winsize(app);
    app->dirty = true;
}

static void
tui_dispatch_event(tui_app_t* app, const tui_event_t* ev)
{
    if (ev->kind == EV_PASTE_START) {
        app->in_paste = true;
        app->paste_prev_cr = false;
        sb_clear(&app->paste_buf);
        return;
    }
    if (ev->kind == EV_PASTE_END) {
        app->in_paste = false;
        app->paste_prev_cr = false;
        if (app->paste_buf.data && app->paste_buf.len > 0) {
            size_t nl_cnt = 0;
            for (size_t pi = 0; pi < app->paste_buf.len; pi++) {
                if (app->paste_buf.data[pi] == '\n') {
                    nl_cnt++;
                }
            }
            if ((nl_cnt >= 3 || app->paste_buf.len >= 240) && app->pasted_count < 8) {
                char* saved = strdup(app->paste_buf.data);
                if (saved) {
                    app->pasted_chunks[app->pasted_count++] = saved;
                    char pill[64];
                    snprintf(pill,
                             sizeof(pill),
                             "[Pasted #%zu: %zu lines, %zu chars]",
                             app->pasted_count,
                             nl_cnt + 1,
                             app->paste_buf.len);
                    tui_insert_bytes(app, pill, strlen(pill));
                } else {
                    tui_insert_bytes(app, app->paste_buf.data, app->paste_buf.len);
                }
            } else {
                tui_insert_bytes(app, app->paste_buf.data, app->paste_buf.len);
            }
            sb_clear(&app->paste_buf);
        }
        return;
    }
    if (app->in_paste) {
        if (ev->kind == EV_ENTER) {
            sb_append_n(&app->paste_buf, "\n", 1);
            app->paste_prev_cr = true;
        } else if (ev->kind == EV_NEWLINE) {
            if (!app->paste_prev_cr) {
                sb_append_n(&app->paste_buf, "\n", 1);
            }
            app->paste_prev_cr = false;
        } else if (ev->kind == EV_TAB) {
            sb_append_n(&app->paste_buf, "\t", 1);
            app->paste_prev_cr = false;
        } else if (ev->kind == EV_CHAR && ev->utf8_len > 0) {
            sb_append_n(&app->paste_buf, ev->utf8, ev->utf8_len);
            app->paste_prev_cr = false;
        }
        return;
    }

    pthread_mutex_lock(&app->state_lock);
    bool ap_pending = app->approval_pending;
    bool ap_fb = app->approval_feedback_mode;
    int  ap_btn = app->approval_btn_idx;
    pthread_mutex_unlock(&app->state_lock);

    /* Approval overlay: allow scrolling transcript in both normal & feedback modes */
    if (ap_pending) {
        int page = app->rows > 10 ? app->rows - 8 : 5;
        if (ev->kind == EV_PGUP || ev->kind == EV_CTRL_B || ev->kind == EV_ALT_V) {
            tui_scroll_by(app, page);
            return;
        }
        if (ev->kind == EV_PGDN) {
            tui_scroll_by(app, -page);
            return;
        }
        if (ev->kind == EV_MOUSE_WHEEL_UP || ev->kind == EV_ALT_UP || ev->kind == EV_SCROLL_UP_LINE) {
            tui_scroll_by(app, 3);
            return;
        }
        if (ev->kind == EV_MOUSE_WHEEL_DOWN || ev->kind == EV_ALT_DOWN || ev->kind == EV_SCROLL_DOWN_LINE) {
            tui_scroll_by(app, -3);
            return;
        }
        if (ev->kind == EV_CTRL_C) {
            tui_request_cancel_active(app, false);
            return;
        }
        if (ev->kind == EV_CTRL_L) {
            app->dirty = true;
            return;
        }

        if (ap_fb) {
            if (ev->kind == EV_ESC) {
                pthread_mutex_lock(&app->state_lock);
                app->approval_feedback_mode = false;
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            } else if (ev->kind == EV_ENTER || ev->kind == EV_NEWLINE) {
                char fb[512] = {0};
                pthread_mutex_lock(&app->state_lock);
                if (app->feedback_input.data) {
                    snprintf(fb, sizeof(fb), "%s", app->feedback_input.data);
                }
                pthread_mutex_unlock(&app->state_lock);
                tui_resolve_approval(app, AI_APPROVAL_DENY, fb);
            } else if (ev->kind == EV_BACKSPACE) {
                pthread_mutex_lock(&app->state_lock);
                if (app->feedback_input.len > 0 && app->feedback_input.data) {
                    size_t p = utf8_prev_char(app->feedback_input.data, app->feedback_input.len);
                    app->feedback_input.data[p] = '\0';
                    app->feedback_input.len = p;
                    app->dirty = true;
                }
                pthread_mutex_unlock(&app->state_lock);
            } else if (ev->kind == EV_CHAR && ev->utf8_len > 0) {
                pthread_mutex_lock(&app->state_lock);
                sb_append_n(&app->feedback_input, ev->utf8, ev->utf8_len);
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            }
            return;
        }

        if (ev->kind == EV_CHAR && ev->utf8_len == 1) {
            char ch = ev->utf8[0];
            if (ch == 'a' || ch == 'A' || ch == 'y' || ch == 'Y' || ch == '1') {
                tui_resolve_approval(app, AI_APPROVAL_ALLOW_ONCE, "");
            } else if (ch == 's' || ch == 'S' || ch == '2') {
                tui_resolve_approval(app, AI_APPROVAL_ALLOW_SESSION, "");
            } else if (ch == 'd' || ch == 'D' || ch == 'n' || ch == 'N' || ch == '3') {
                tui_resolve_approval(app, AI_APPROVAL_DENY, "Denied by user");
            } else if (ch == 'f' || ch == 'F' || ch == '4') {
                pthread_mutex_lock(&app->state_lock);
                app->approval_feedback_mode = true;
                sb_clear(&app->feedback_input);
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            } else if (ch == 'p' || ch == 'P' || ch == '5') {
                char cmd_copy[1024] = {0};
                char ws_copy[PATH_MAX] = {0};
                char pfx[128] = {0};
                pthread_mutex_lock(&app->state_lock);
                snprintf(cmd_copy, sizeof(cmd_copy), "%s", app->approval_req.command);
                snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
                pthread_mutex_unlock(&app->state_lock);
                derive_exec_rule_prefix(cmd_copy, pfx, sizeof(pfx));
                if (pfx[0]) {
                    char err[256] = {0};
                    if (pico_coding_config_persist_exec_rule(
                            pfx, AI_EXEC_RULE_ALLOW, false, ws_copy, err, sizeof(err)) == 0) {
                        reload_exec_policy_from_disk(app);
                        char nmsg[256];
                        snprintf(nmsg, sizeof(nmsg), "Saved persistent allow rule: %s", pfx);
                        tui_add_system_msg(app, nmsg);
                    }
                }
                tui_resolve_approval(app, AI_APPROVAL_ALLOW_SESSION, "");
            }
        } else if (ev->kind == EV_TAB || ev->kind == EV_RIGHT) {
            pthread_mutex_lock(&app->state_lock);
            app->approval_btn_idx = (ap_btn + 1) % 5;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        } else if (ev->kind == EV_LEFT) {
            pthread_mutex_lock(&app->state_lock);
            app->approval_btn_idx = (ap_btn + 4) % 5;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        } else if (ev->kind == EV_ENTER) {
            if (ap_btn == 3) {
                pthread_mutex_lock(&app->state_lock);
                app->approval_feedback_mode = true;
                sb_clear(&app->feedback_input);
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            } else if (ap_btn == 4) {
                char cmd_copy[1024] = {0};
                char ws_copy[PATH_MAX] = {0};
                char pfx[128] = {0};
                pthread_mutex_lock(&app->state_lock);
                snprintf(cmd_copy, sizeof(cmd_copy), "%s", app->approval_req.command);
                snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
                pthread_mutex_unlock(&app->state_lock);
                derive_exec_rule_prefix(cmd_copy, pfx, sizeof(pfx));
                if (pfx[0]) {
                    char err[256] = {0};
                    if (pico_coding_config_persist_exec_rule(
                            pfx, AI_EXEC_RULE_ALLOW, false, ws_copy, err, sizeof(err)) == 0) {
                        reload_exec_policy_from_disk(app);
                        char nmsg[256];
                        snprintf(nmsg, sizeof(nmsg), "Saved persistent allow rule: %s", pfx);
                        tui_add_system_msg(app, nmsg);
                    }
                }
                tui_resolve_approval(app, AI_APPROVAL_ALLOW_SESSION, "");
            } else {
                ai_approval_decision_t dec =
                    ap_btn == 0 ? AI_APPROVAL_ALLOW_ONCE
                                : (ap_btn == 1 ? AI_APPROVAL_ALLOW_SESSION : AI_APPROVAL_DENY);
                tui_resolve_approval(app, dec, dec == AI_APPROVAL_DENY ? "Denied by user" : "");
            }
        }
        /* EV_UP, EV_DOWN, EV_SHIFT_TAB, EV_MOUSE_OTHER, EV_UNKNOWN_SEQ safely ignored */
        return;
    }

    /* Interactive request_user_input overlay */
    pthread_mutex_lock(&app->state_lock);
    bool ui_pending = app->user_input_pending && !ap_pending;
    bool ui_custom = app->ui_custom_mode;
    int  ui_q_idx = app->ui_q_idx;
    int  ui_q_cnt = app->ui_q_count;
    int  ui_opt_sel = app->ui_opt_sel;
    int  ui_opt_cnt = (ui_q_idx >= 0 && ui_q_idx < 3) ? app->ui_questions[ui_q_idx].opt_count : 0;
    pthread_mutex_unlock(&app->state_lock);

    if (ui_pending) {
        int page = app->rows > 10 ? app->rows - 8 : 5;
        if (ev->kind == EV_PGUP || ev->kind == EV_CTRL_B || ev->kind == EV_ALT_V) {
            tui_scroll_by(app, page);
            return;
        }
        if (ev->kind == EV_PGDN) {
            tui_scroll_by(app, -page);
            return;
        }
        if (ev->kind == EV_MOUSE_WHEEL_UP || ev->kind == EV_ALT_UP || ev->kind == EV_SCROLL_UP_LINE) {
            tui_scroll_by(app, 3);
            return;
        }
        if (ev->kind == EV_MOUSE_WHEEL_DOWN || ev->kind == EV_ALT_DOWN || ev->kind == EV_SCROLL_DOWN_LINE) {
            tui_scroll_by(app, -3);
            return;
        }
        if (ev->kind == EV_CTRL_C) {
            pthread_mutex_lock(&app->state_lock);
            app->user_input_cancelled = true;
            app->user_input_resolved = true;
            app->turn_cancel = true;
            pthread_cond_broadcast(&app->user_input_cond);
            pthread_mutex_unlock(&app->state_lock);
            return;
        }
        if (ui_custom) {
            if (ev->kind == EV_ESC) {
                pthread_mutex_lock(&app->state_lock);
                if (ui_opt_cnt > 0) {
                    app->ui_custom_mode = false;
                } else {
                    app->user_input_cancelled = true;
                    app->user_input_resolved = true;
                    pthread_cond_broadcast(&app->user_input_cond);
                }
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            } else if (ev->kind == EV_ENTER || ev->kind == EV_NEWLINE) {
                pthread_mutex_lock(&app->state_lock);
                snprintf(app->ui_answers[ui_q_idx],
                         sizeof(app->ui_answers[0]),
                         "%s",
                         app->ui_custom_input.data ? app->ui_custom_input.data : "");
                sb_clear(&app->ui_custom_input);
                if (ui_q_idx + 1 < ui_q_cnt) {
                    app->ui_q_idx++;
                    app->ui_opt_sel = 0;
                    app->ui_custom_mode = (app->ui_questions[app->ui_q_idx].opt_count == 0);
                } else {
                    app->user_input_resolved = true;
                    pthread_cond_broadcast(&app->user_input_cond);
                }
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            } else if (ev->kind == EV_BACKSPACE) {
                pthread_mutex_lock(&app->state_lock);
                if (app->ui_custom_input.len > 0 && app->ui_custom_input.data) {
                    size_t p = utf8_prev_char(app->ui_custom_input.data, app->ui_custom_input.len);
                    app->ui_custom_input.data[p] = '\0';
                    app->ui_custom_input.len = p;
                    app->dirty = true;
                }
                pthread_mutex_unlock(&app->state_lock);
            } else if (ev->kind == EV_CHAR && ev->utf8_len > 0) {
                pthread_mutex_lock(&app->state_lock);
                sb_append_n(&app->ui_custom_input, ev->utf8, ev->utf8_len);
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            }
            return;
        }
        int total_choices = ui_opt_cnt + 1;
        if (ev->kind == EV_ESC) {
            pthread_mutex_lock(&app->state_lock);
            app->user_input_cancelled = true;
            app->user_input_resolved = true;
            pthread_cond_broadcast(&app->user_input_cond);
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        } else if (ev->kind == EV_UP || ev->kind == EV_CTRL_P) {
            pthread_mutex_lock(&app->state_lock);
            app->ui_opt_sel = (ui_opt_sel + total_choices - 1) % total_choices;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        } else if (ev->kind == EV_DOWN || ev->kind == EV_CTRL_N) {
            pthread_mutex_lock(&app->state_lock);
            app->ui_opt_sel = (ui_opt_sel + 1) % total_choices;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        } else if (ev->kind == EV_CHAR && ev->utf8_len == 1 &&
                   ev->utf8[0] >= '1' && ev->utf8[0] <= '6') {
            int pick = (int)(ev->utf8[0] - '1');
            if (pick < ui_opt_cnt) {
                pthread_mutex_lock(&app->state_lock);
                char chosen[96];
                memcpy(chosen, app->ui_questions[ui_q_idx].opt_labels[pick], sizeof(chosen));
                chosen[sizeof(chosen) - 1] = '\0';
                snprintf(app->ui_answers[ui_q_idx], sizeof(app->ui_answers[0]), "%s", chosen);
                if (ui_q_idx + 1 < ui_q_cnt) {
                    app->ui_q_idx++;
                    app->ui_opt_sel = 0;
                    app->ui_custom_mode = (app->ui_questions[app->ui_q_idx].opt_count == 0);
                } else {
                    app->user_input_resolved = true;
                    pthread_cond_broadcast(&app->user_input_cond);
                }
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
            }
        } else if (ev->kind == EV_ENTER) {
            pthread_mutex_lock(&app->state_lock);
            if (ui_opt_sel >= ui_opt_cnt) {
                app->ui_custom_mode = true;
                sb_clear(&app->ui_custom_input);
            } else {
                char chosen[96];
                memcpy(chosen, app->ui_questions[ui_q_idx].opt_labels[ui_opt_sel], sizeof(chosen));
                chosen[sizeof(chosen) - 1] = '\0';
                snprintf(app->ui_answers[ui_q_idx], sizeof(app->ui_answers[0]), "%s", chosen);
                if (ui_q_idx + 1 < ui_q_cnt) {
                    app->ui_q_idx++;
                    app->ui_opt_sel = 0;
                    app->ui_custom_mode = (app->ui_questions[app->ui_q_idx].opt_count == 0);
                } else {
                    app->user_input_resolved = true;
                    pthread_cond_broadcast(&app->user_input_cond);
                }
            }
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        }
        return;
    }

    /* Interactive modal pickers */
    if (app->modal_kind != MODAL_NONE) {
        int idx_map[256];
        int fcnt = tui_modal_filtered_indices(app, idx_map, 256);
        if (ev->kind == EV_ESC || ev->kind == EV_CTRL_C) {
            tui_modal_close(app);
        } else if (ev->kind == EV_UP || ev->kind == EV_CTRL_P || ev->kind == EV_MOUSE_WHEEL_UP) {
            if (fcnt > 0) {
                app->modal_sel = (app->modal_sel + fcnt - 1) % fcnt;
                app->dirty = true;
            }
        } else if (ev->kind == EV_DOWN || ev->kind == EV_CTRL_N || ev->kind == EV_MOUSE_WHEEL_DOWN) {
            if (fcnt > 0) {
                app->modal_sel = (app->modal_sel + 1) % fcnt;
                app->dirty = true;
            }
        } else if (ev->kind == EV_PGUP) {
            if (fcnt > 0) {
                app->modal_sel -= 8;
                if (app->modal_sel < 0) {
                    app->modal_sel = 0;
                }
                app->dirty = true;
            }
        } else if (ev->kind == EV_PGDN) {
            if (fcnt > 0) {
                app->modal_sel += 8;
                if (app->modal_sel >= fcnt) {
                    app->modal_sel = fcnt - 1;
                }
                app->dirty = true;
            }
        } else if (ev->kind == EV_ENTER) {
            tui_modal_apply_selected(app);
        } else if (app->modal_kind == MODAL_FEATURES && ev->kind == EV_CHAR &&
                   ev->utf8_len == 1 && ev->utf8[0] == ' ') {
            if (fcnt > 0 && app->modal_sel >= 0 && app->modal_sel < fcnt) {
                const char* fv = app->modal_items[idx_map[app->modal_sel]].value;
                tui_toggle_feature_item(app, fv, app->modal_sel);
            }
        } else if (app->modal_kind == MODAL_MCP && ev->kind == EV_CHAR && ev->utf8_len == 1 &&
                   (ev->utf8[0] == ' ' || ev->utf8[0] == 'e' || ev->utf8[0] == 'E')) {
            if (fcnt > 0 && app->modal_sel >= 0 && app->modal_sel < fcnt) {
                const tui_modal_item_t sel = app->modal_items[idx_map[app->modal_sel]];
                int                    keep_sel = app->modal_sel;
                char                   err[256] = {0};
                if (coding_local_mcp_set_enabled(sel.value, !sel.active, err, sizeof(err)) == 0) {
                    char msg[192];
                    snprintf(msg,
                             sizeof(msg),
                             "MCP '%.100s' %s.",
                             sel.value,
                             !sel.active ? "enabled" : "disabled");
                    tui_add_system_msg(app, msg);
                    tui_modal_open_mcp(app);
                    if (keep_sel >= 0 && (size_t)keep_sel < app->modal_count) {
                        app->modal_sel = keep_sel;
                    }
                    app->dirty = true;
                } else {
                    tui_add_error_msg(app, err[0] ? err : "failed to toggle MCP server");
                }
            }
        } else if (app->modal_kind == MODAL_MCP && ev->kind == EV_CHAR && ev->utf8_len == 1 &&
                   (ev->utf8[0] == 't' || ev->utf8[0] == 'T')) {
            tui_modal_apply_selected(app);
        } else if (app->modal_filterable && ev->kind == EV_BACKSPACE) {
            if (app->modal_filter.len > 0 && app->modal_filter.data) {
                size_t p = utf8_prev_char(app->modal_filter.data, app->modal_filter.len);
                app->modal_filter.data[p] = '\0';
                app->modal_filter.len = p;
                app->modal_sel = 0;
                app->modal_scroll = 0;
                app->dirty = true;
            }
        } else if (app->modal_filterable && ev->kind == EV_CHAR && ev->utf8_len > 0) {
            sb_append_n(&app->modal_filter, ev->utf8, ev->utf8_len);
            app->modal_sel = 0;
            app->modal_scroll = 0;
            app->dirty = true;
        }
        return;
    }

    switch (ev->kind) {
    case EV_ESC: {
        int          dummy_idx[TUI_MAX_POPUP_ITEMS];
        int          pcnt = 0;
        popup_kind_t pk = tui_update_popup(app, dummy_idx, &pcnt);
        if (pk != POPUP_NONE) {
            app->popup_dismissed = true;
        } else if (app->input.len > 0) {
            sb_clear(&app->input);
            app->cursor = 0;
        } else if (app->queued_prompt.len > 0) {
            sb_clear(&app->queued_prompt);
        } else if (tui_is_running(app)) {
            tui_request_cancel_active(app, true);
            app->last_idle_esc_ms = 0;
        } else {
            int64_t now_ms = tui_monotonic_ms();
            if (app->last_idle_esc_ms > 0 && now_ms - app->last_idle_esc_ms <= 600 &&
                app->undo_stack.turn_count > 0) {
                app->last_idle_esc_ms = 0;
                tui_modal_open_rewind(app);
            } else {
                app->last_idle_esc_ms = now_ms;
            }
        }
        app->dirty = true;
        break;
    }
    case EV_SHIFT_TAB:
        tui_cycle_mode(app);
        break;
    case EV_NEWLINE:
        tui_insert_bytes(app, "\n", 1);
        break;
    case EV_ENTER:
        if (app->cursor > 0 && app->input.data && app->input.data[app->cursor - 1] == '\\') {
            tui_delete_prev_char(app);
            tui_insert_bytes(app, "\n", 1);
        } else {
            int          pidx[TUI_MAX_POPUP_ITEMS];
            int          pcnt = 0;
            popup_kind_t pk = tui_update_popup(app, pidx, &pcnt);
            const char*  inp = app->input.data ? app->input.data : "";
            if (pk == POPUP_SLASH && pcnt > 0 &&
                (app->popup_sel > 0 || !is_exact_slash_cmd(inp))) {
                int         sel = (app->popup_sel >= 0 && app->popup_sel < pcnt) ? app->popup_sel : 0;
                const char* cmd = k_slash_cmds[pidx[sel]].cmd;
                size_t      clen = strlen(cmd);
                sb_clear(&app->input);
                sb_append(&app->input, cmd);
                app->cursor = app->input.len;
                app->popup_sel = 0;
                if (clen > 0 && cmd[clen - 1] != ' ') {
                    tui_submit_input(app);
                } else {
                    app->dirty = true;
                }
            } else {
                tui_submit_input(app);
            }
        }
        break;
    case EV_TAB:
        tui_accept_popup(app);
        break;
    case EV_BACKSPACE:
        tui_delete_prev_char(app);
        break;
    case EV_DELETE:
        tui_delete_curr_char(app);
        break;
    case EV_UP: {
        int          dummy_idx[TUI_MAX_POPUP_ITEMS];
        int          pcnt = 0;
        popup_kind_t pk = tui_update_popup(app, dummy_idx, &pcnt);
        if (pk != POPUP_NONE && pcnt > 1) {
            app->popup_sel = (app->popup_sel + pcnt - 1) % pcnt;
            app->dirty = true;
        } else if (app->input.len == 0 &&
                   (app->scroll_offset > 0 || (app->hist_count == 0 && app->last_max_scroll > 0))) {
            tui_scroll_by(app, 2);
        } else if (!tui_move_cursor_vertical(app, -1)) {
            tui_history_move(app, -1);
        }
        break;
    }
    case EV_DOWN: {
        int          dummy_idx[TUI_MAX_POPUP_ITEMS];
        int          pcnt = 0;
        popup_kind_t pk = tui_update_popup(app, dummy_idx, &pcnt);
        if (pk != POPUP_NONE && pcnt > 1) {
            app->popup_sel = (app->popup_sel + 1) % pcnt;
            app->dirty = true;
        } else if (app->input.len == 0 && app->scroll_offset > 0) {
            tui_scroll_by(app, -2);
        } else if (!tui_move_cursor_vertical(app, 1)) {
            tui_history_move(app, 1);
        }
        break;
    }
    case EV_LEFT:
        if (app->input.data && app->cursor > 0) {
            app->cursor = utf8_prev_char(app->input.data, app->cursor);
            app->dirty = true;
        }
        break;
    case EV_RIGHT:
        if (app->input.data && app->cursor < app->input.len) {
            app->cursor = utf8_next_char(app->input.data, app->input.len, app->cursor, NULL);
            app->dirty = true;
        }
        break;
    case EV_WORD_LEFT:
        tui_move_word_left(app);
        break;
    case EV_WORD_RIGHT:
        tui_move_word_right(app);
        break;
    case EV_DELETE_WORD_RIGHT:
        tui_delete_next_word(app);
        break;
    case EV_HOME:
        if (app->input.len == 0) {
            tui_scroll_by(app, app->last_max_scroll);
        } else {
            app->cursor = 0;
            app->dirty = true;
        }
        break;
    case EV_END:
        if (app->input.len == 0) {
            pthread_mutex_lock(&app->state_lock);
            app->scroll_offset = 0;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
        } else {
            app->cursor = app->input.len;
            app->dirty = true;
        }
        break;
    case EV_PGUP:
    case EV_CTRL_B:
    case EV_ALT_V:
        tui_scroll_by(app, app->rows > 10 ? app->rows - 8 : 5);
        break;
    case EV_PGDN:
        tui_scroll_by(app, -(app->rows > 10 ? app->rows - 8 : 5));
        break;
    case EV_MOUSE_WHEEL_UP:
    case EV_SCROLL_UP_LINE:
        tui_scroll_by(app, 3);
        break;
    case EV_ALT_UP:
        if (app->queued_prompt.len > 0 && app->input.len == 0 && app->scroll_offset == 0) {
            sb_clear(&app->input);
            sb_append_n(&app->input, app->queued_prompt.data, app->queued_prompt.len);
            app->cursor = app->input.len;
            sb_clear(&app->queued_prompt);
            app->dirty = true;
        } else {
            tui_scroll_by(app, 3);
        }
        break;
    case EV_MOUSE_WHEEL_DOWN:
    case EV_SCROLL_DOWN_LINE:
    case EV_ALT_DOWN:
        tui_scroll_by(app, -3);
        break;
    case EV_ALT_M: {
        pthread_mutex_lock(&app->state_lock);
        app->mouse_scroll_enabled = !app->mouse_scroll_enabled;
        bool on = app->mouse_scroll_enabled;
        pthread_mutex_unlock(&app->state_lock);
        tui_apply_mouse_scroll_seq(on);
        tui_add_system_msg(app,
                           on ? "SGR mouse capture: ON (hold Shift+drag to select; Alt+M or /mouse off for native drag + alt-scroll)"
                              : "SGR mouse capture: OFF (native drag selection + terminal alternate-scroll enabled)");
        break;
    }
    case EV_ALT_R:
        tui_retry_last_failed_turn(app);
        break;
    case EV_CTRL_C: {
        pthread_mutex_lock(&app->state_lock);
        bool running = app->turn_running;
        pthread_mutex_unlock(&app->state_lock);
        if (running) {
            tui_request_cancel_active(app, true);
        }
        if (!running) {
            if (app->input.len > 0) {
                sb_clear(&app->input);
                app->cursor = 0;
                app->ctrl_c_warned = false;
            } else if (app->ctrl_c_warned) {
                app->quit_requested = true;
            } else {
                app->ctrl_c_warned = true;
            }
        }
        app->dirty = true;
        break;
    }
    case EV_CTRL_D:
        if (app->input.len == 0) {
            app->quit_requested = true;
            tui_request_cancel_active(app, false);
        } else {
            tui_delete_curr_char(app);
        }
        break;
    case EV_CTRL_L:
        app->dirty = true;
        break;
    case EV_CTRL_O:
        pthread_mutex_lock(&app->state_lock);
        app->expand_outputs = !app->expand_outputs;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        break;
    case EV_CTRL_T:
        pthread_mutex_lock(&app->state_lock);
        app->show_thinking = !app->show_thinking;
        app->dirty = true;
        pthread_mutex_unlock(&app->state_lock);
        break;
    case EV_CTRL_A:
        app->cursor = 0;
        app->dirty = true;
        break;
    case EV_CTRL_E:
        app->cursor = app->input.len;
        app->dirty = true;
        break;
    case EV_CTRL_F:
        tui_modal_open_find(app);
        break;
    case EV_CTRL_Z:
        tui_suspend_to_shell(app);
        break;
    case EV_CTRL_U:
        if (app->input.data && app->cursor > 0) {
            memmove(app->input.data, app->input.data + app->cursor, app->input.len - app->cursor + 1);
            app->input.len -= app->cursor;
            app->cursor = 0;
            app->dirty = true;
        }
        break;
    case EV_CTRL_K:
        if (app->input.data) {
            app->input.data[app->cursor] = '\0';
            app->input.len = app->cursor;
            app->dirty = true;
        }
        break;
    case EV_CTRL_W:
    case EV_DELETE_WORD_LEFT:
        if (app->input.data && app->cursor > 0) {
            size_t p = app->cursor;
            while (p > 0 && (app->input.data[p - 1] == ' ' || app->input.data[p - 1] == '\t' ||
                             app->input.data[p - 1] == '\n')) {
                p--;
            }
            while (p > 0 && app->input.data[p - 1] != ' ' && app->input.data[p - 1] != '\t' &&
                   app->input.data[p - 1] != '\n') {
                p = utf8_prev_char(app->input.data, p);
            }
            memmove(app->input.data + p, app->input.data + app->cursor, app->input.len - app->cursor + 1);
            app->input.len -= (app->cursor - p);
            app->cursor = p;
            app->dirty = true;
        }
        break;
    case EV_CTRL_R:
        tui_modal_open_hist_search(app);
        break;
    case EV_CTRL_G:
        tui_open_external_editor(app);
        break;
    case EV_CTRL_P:
        tui_history_move(app, -1);
        break;
    case EV_CTRL_N:
        tui_history_move(app, 1);
        break;
    case EV_CHAR:
        if (ev->utf8_len > 0) {
            tui_insert_bytes(app, ev->utf8, ev->utf8_len);
        }
        break;
    case EV_MOUSE_OTHER:
    case EV_UNKNOWN_SEQ:
    case EV_NONE:
    default:
        break;
    }
}

static void
tui_process_in_buf(tui_app_t* app, bool flush_esc)
{
    size_t consumed_total = 0;
    while (consumed_total < app->in_len && !app->quit_requested) {
        tui_event_t ev;
        size_t      c = tui_decode_one_event(
            app, app->in_buf + consumed_total, app->in_len - consumed_total, &ev, flush_esc);
        if (c == 0) {
            break;
        }
        consumed_total += c;
        app->esc_pending = false;
        /* Detect terminal alternate-scroll (?1007h) mouse-wheel arrow bursts (e.g. 3x Up/Down in one read) */
        if (!app->in_paste && app->modal_kind == MODAL_NONE && (ev.kind == EV_UP || ev.kind == EV_DOWN)) {
            int    burst = 1;
            size_t peek = consumed_total;
            while (peek < app->in_len) {
                tui_event_t next_ev;
                size_t      nc = tui_decode_one_event(
                    app, app->in_buf + peek, app->in_len - peek, &next_ev, false);
                if (nc == 0 || next_ev.kind != ev.kind) {
                    break;
                }
                peek += nc;
                burst++;
            }
            if (burst >= 2) {
                consumed_total = peek;
                tui_scroll_by(app, (ev.kind == EV_UP) ? burst : -burst);
                continue;
            }
        }
        tui_dispatch_event(app, &ev);
    }
    if (consumed_total > 0) {
        size_t rem = app->in_len - consumed_total;
        if (rem > 0) {
            memmove(app->in_buf, app->in_buf + consumed_total, rem);
        }
        app->in_len = rem;
    }
    if (app->in_len > 0 && !flush_esc) {
        if (!app->esc_pending) {
            app->esc_pending = true;
            clock_gettime(CLOCK_MONOTONIC, &app->esc_since);
        }
    } else {
        app->esc_pending = false;
    }
}

static void
tui_handle_input_buf(tui_app_t* app, const char* buf, size_t n)
{
    size_t off = 0;
    while (off < n && !app->quit_requested) {
        size_t space = TUI_IN_BUF_CAP - app->in_len;
        if (space == 0) {
            tui_process_in_buf(app, true);
            space = TUI_IN_BUF_CAP - app->in_len;
            if (space == 0) {
                app->in_len = 0;
                space = TUI_IN_BUF_CAP;
            }
        }
        size_t take = (n - off < space) ? (n - off) : space;
        memcpy(app->in_buf + app->in_len, buf + off, take);
        app->in_len += take;
        off += take;
        tui_process_in_buf(app, false);
    }
}

/* -------------------------------------------------------------------------- */
/* Entry point                                                                */
/* -------------------------------------------------------------------------- */

static void
tui_update_winsize(tui_app_t* app)
{
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
        app->rows = ws.ws_row;
        app->cols = ws.ws_col;
    } else {
        app->rows = 24;
        app->cols = 80;
    }
    app->dirty = true;
}

int
pico_tui_run(const pico_tui_options_t* opts)
{
    if (!opts || !opts->workspace_root) {
        return 1;
    }
    setlocale(LC_ALL, "");

    if (tcgetattr(STDIN_FILENO, &g_orig_termios) != 0) {
        return 1;
    }

    tui_app_t app;
    memset(&app, 0, sizeof(app));
    app.wake_pipe[0] = -1;
    app.wake_pipe[1] = -1;
    app.hist_pos = -1;
    pthread_mutex_init(&app.state_lock, NULL);
    pthread_cond_init(&app.approval_cond, NULL);
    pthread_cond_init(&app.user_input_cond, NULL);
    app.status_show_git = true;
    app.status_show_tokens = true;
    app.status_show_effort = true;
    {
        const char* nc = getenv("NO_COLOR");
        snprintf(app.theme, sizeof(app.theme), "%s", (nc && nc[0]) ? "mono" : "codex");
    }
    ai_approval_session_cache_init(&app.approval_cache);
    pico_undo_stack_init(&app.undo_stack);
    app.history = csilk_json_array();
    pico_cli_session_generate_id(app.session_id, sizeof(app.session_id));

    snprintf(app.workspace_root, sizeof(app.workspace_root), "%s", opts->workspace_root);
    app.sandbox = opts->sandbox;
    app.approval = opts->approval;
    app.max_turns = opts->max_turns > 0 ? opts->max_turns : AI_CODING_DEFAULT_MAX_TURNS;
    app.context_window = opts->context_window;
    app.ephemeral = opts->ephemeral;
    app.extra_writable_dir_count = 0;
    for (size_t ei = 0;
         ei < opts->extra_writable_dir_count && ei < AI_MAX_EXTRA_WRITABLE_DIRS;
         ei++) {
        if (opts->extra_writable_dirs[ei] && opts->extra_writable_dirs[ei][0]) {
            snprintf(app.extra_writable_dirs[app.extra_writable_dir_count++],
                     PATH_MAX,
                     "%s",
                     opts->extra_writable_dirs[ei]);
        }
    }
    app.enable_thinking = opts->enable_thinking;
    app.show_thinking = opts->enable_thinking;
    app.enable_web_search = opts->enable_web_search;
    {
        pico_coding_config_t scfg;
        pico_coding_config_load(app.workspace_root, NULL, &scfg);
        app.enable_subagents = scfg.has_subagents_enabled ? scfg.subagents_enabled : true;
        snprintf(app.subagent_auto_mode,
                 sizeof(app.subagent_auto_mode),
                 "%s",
                 scfg.has_subagent_auto_mode ? scfg.subagent_auto_mode : "auto");
        coding_subagent_set_limits(scfg.subagent_max_concurrent,
                                   scfg.subagent_max_depth,
                                   scfg.subagent_default_max_turns);
        coding_subagent_set_auto_mode(
            coding_subagent_auto_mode_from_string(app.subagent_auto_mode));
        if (scfg.web_search_mode[0]) {
            ai_web_search_set_mode(scfg.web_search_mode);
        }
        if (scfg.tui_theme[0]) {
            const char* nc = getenv("NO_COLOR");
            if (!(nc && nc[0])) {
                snprintf(app.theme, sizeof(app.theme), "%.15s", scfg.tui_theme);
            }
        }
    }
    app.auto_compact_pct = (opts->auto_compact_pct == 0) ? 80 : opts->auto_compact_pct;
    app.enable_bell = opts->enable_bell;
    app.mouse_scroll_enabled = opts->enable_mouse_scroll;
    app.history_disabled = opts->history_disabled;
    coding_context_get_personality(app.personality, sizeof(app.personality));
    if (opts->notify_cmd && opts->notify_cmd[0]) {
        snprintf(app.notify_cmd, sizeof(app.notify_cmd), "%s", opts->notify_cmd);
    }
    for (size_t ii = 0; ii < opts->image_count && ii < AI_VISION_MAX_IMAGES; ii++) {
        if (opts->image_paths[ii] && opts->image_paths[ii][0]) {
            char resolved[PATH_MAX];
            char ierr[256] = {0};
            if (coding_resolve_path(app.workspace_root, opts->image_paths[ii], false, true, false, resolved, sizeof(resolved), ierr, sizeof(ierr)) == 0 &&
                access(resolved, R_OK) == 0) {
                snprintf(app.pending_images[app.pending_image_count++], PATH_MAX, "%s", resolved);
            }
        }
    }
    app.bwrap_ok = coding_bwrap_available();
    app.landlock_ok = coding_landlock_available();
    app.landlock_abi = coding_landlock_abi_version();
    coding_hooks_run_session_start(
        app.workspace_root,
        app.session_id,
        (opts->resume_session_id || opts->continue_latest) ? "resume" : "tui",
        &app.session_start_hook_ctx);
    char prov_eff[64] = {0};
    char model_eff[128] = {0};
    char prov_warn[256] = {0};
    bool prov_ready = pico_cli_check_provider_ready(
        opts->provider, prov_eff, sizeof(prov_eff), model_eff, sizeof(model_eff), prov_warn, sizeof(prov_warn));
    if (opts->provider) {
        snprintf(app.provider, sizeof(app.provider), "%s", opts->provider);
    } else if (prov_eff[0]) {
        snprintf(app.provider, sizeof(app.provider), "%s", prov_eff);
    }
    if (opts->model) {
        snprintf(app.model, sizeof(app.model), "%s", opts->model);
    } else if (model_eff[0]) {
        snprintf(app.model, sizeof(app.model), "%s", model_eff);
    }
    if (opts->reasoning_effort && opts->reasoning_effort[0] &&
        strcmp(opts->reasoning_effort, "auto") != 0) {
        snprintf(app.reasoning_effort, sizeof(app.reasoning_effort), "%s", opts->reasoning_effort);
    }

    if (pipe(app.wake_pipe) == 0) {
        for (int k = 0; k < 2; k++) {
            int fl = fcntl(app.wake_pipe[k], F_GETFL, 0);
            if (fl >= 0) {
                (void)fcntl(app.wake_pipe[k], F_SETFL, fl | O_NONBLOCK);
            }
            int ffl = fcntl(app.wake_pipe[k], F_GETFD, 0);
            if (ffl >= 0) {
                (void)fcntl(app.wake_pipe[k], F_SETFD, ffl | FD_CLOEXEC);
            }
        }
        g_wake_write_fd = app.wake_pipe[1];
    }
    coding_subagent_set_event_callback(tui_on_subagent_event, &app);

    atexit(tui_restore_terminal);
    app.hist_count = app.history_disabled
                         ? 0
                         : (int)pico_cli_history_load(app.input_hist, TUI_MAX_INPUT_HIST);
    tui_enter_raw_screen(app.mouse_scroll_enabled);

    g_fatal_sig = 0;
    g_resize_flag = 0;
    g_cont_flag = 0;
    struct sigaction sa_winch;
    memset(&sa_winch, 0, sizeof(sa_winch));
    sa_winch.sa_handler = tui_sigwinch_handler;
    sigemptyset(&sa_winch.sa_mask);
    sigaction(SIGWINCH, &sa_winch, NULL);

    struct sigaction sa_cont;
    memset(&sa_cont, 0, sizeof(sa_cont));
    sa_cont.sa_handler = tui_sigcont_handler;
    sigemptyset(&sa_cont.sa_mask);
    sigaction(SIGCONT, &sa_cont, NULL);

    struct sigaction sa_term;
    memset(&sa_term, 0, sizeof(sa_term));
    sa_term.sa_handler = tui_fatal_sig_handler;
    sigemptyset(&sa_term.sa_mask);
    sigaction(SIGTERM, &sa_term, NULL);
    sigaction(SIGHUP, &sa_term, NULL);

    tui_refresh_git_summary(&app);
    tui_update_winsize(&app);

    pthread_mutex_lock(&app.state_lock);
    tui_add_entry_locked(&app, ENTRY_BANNER, "", "");
    app.scroll_offset = 0;
    app.scroll_target_entry = -1;
    pthread_mutex_unlock(&app.state_lock);

    if (!prov_ready && prov_warn[0]) {
        tui_add_error_msg(&app, prov_warn);
    }

    if (opts->resume_session_id || opts->continue_latest) {
        char target_id[64] = {0};
        if (opts->resume_session_id) {
            snprintf(target_id, sizeof(target_id), "%s", opts->resume_session_id);
        } else if (pico_cli_session_find_latest(app.workspace_root, target_id, sizeof(target_id)) != 0) {
            target_id[0] = '\0';
        }
        if (target_id[0]) {
            pico_cli_session_meta_t loaded;
            csilk_json_t*           lhist = NULL;
            if (pico_cli_session_load(target_id, &loaded, &lhist) == 0 && lhist) {
                pthread_mutex_lock(&app.state_lock);
                csilk_json_free(app.history);
                app.history = lhist;
                if (opts->fork_session) {
                    pico_cli_session_generate_id(app.session_id, sizeof(app.session_id));
                } else {
                    snprintf(app.session_id, sizeof(app.session_id), "%s", loaded.id);
                }
                if (!opts->model && loaded.model[0]) {
                    snprintf(app.model, sizeof(app.model), "%s", loaded.model);
                }
                if (!opts->provider && loaded.provider[0]) {
                    snprintf(app.provider, sizeof(app.provider), "%s", loaded.provider);
                }
                app.session_total_tokens = loaded.total_tokens;
                app.compact_count = loaded.compact_count;
                app.last_prompt_tokens = loaded.last_prompt_tokens;
                app.session_cost = loaded.total_cost;
                tui_rebuild_transcript_from_history_locked(&app);
                char rmsg[180];
                snprintf(rmsg,
                         sizeof(rmsg),
                         "%s session %s (%zu messages).",
                         opts->fork_session ? "Forked" : "Resumed",
                         app.session_id,
                         csilk_json_array_size(app.history));
                tui_add_entry_locked(&app, ENTRY_SYSTEM, "", rmsg);
                pthread_mutex_unlock(&app.state_lock);
            }
        }
    }

    if (opts->initial_prompt && opts->initial_prompt[0]) {
        tui_start_turn(&app, opts->initial_prompt);
    } else if (opts->open_resume_picker) {
        tui_modal_open_resume(&app);
    }

    tui_render_frame(&app);

    while (!app.quit_requested && !g_fatal_sig) {
        struct pollfd pfds[2];
        nfds_t        nfds = 0;
        pfds[nfds].fd = STDIN_FILENO;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
        int wake_idx = -1;
        if (app.wake_pipe[0] >= 0) {
            wake_idx = (int)nfds;
            pfds[nfds].fd = app.wake_pipe[0];
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int timeout_ms = 100;
        if (app.esc_pending) {
            int64_t el = elapsed_ms_since(&app.esc_since);
            if (el >= TUI_ESC_TIMEOUT_MS) {
                tui_process_in_buf(&app, true);
                if (app.dirty) {
                    tui_render_frame(&app);
                }
                continue;
            }
            int rem = (int)(TUI_ESC_TIMEOUT_MS - el);
            timeout_ms = rem < 1 ? 1 : rem;
        }

        int prc = poll(pfds, nfds, timeout_ms);
        if (g_fatal_sig) {
            break;
        }
        if (g_resize_flag) {
            g_resize_flag = 0;
            tui_update_winsize(&app);
        }
        if (g_cont_flag) {
            g_cont_flag = 0;
            if (!g_term_raw_active) {
                tui_enter_raw_screen(app.mouse_scroll_enabled);
            }
            tui_update_winsize(&app);
            app.dirty = true;
        }
        if (prc > 0 && wake_idx >= 0 && (pfds[wake_idx].revents & POLLIN)) {
            char drain[64];
            while (read(app.wake_pipe[0], drain, sizeof(drain)) > 0) {
            }
        }
        if (prc > 0 && (pfds[0].revents & POLLIN)) {
            char    ibuf[2048];
            ssize_t n = read(STDIN_FILENO, ibuf, sizeof(ibuf) - 1);
            if (n > 0) {
                ibuf[n] = '\0';
                tui_handle_input_buf(&app, ibuf, (size_t)n);
            } else if (n == 0) {
                app.quit_requested = true;
                break;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                app.quit_requested = true;
                break;
            }
        } else if (prc > 0 && (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL))) {
            app.quit_requested = true;
            break;
        } else if (prc == 0) {
            if (app.esc_pending && elapsed_ms_since(&app.esc_since) >= TUI_ESC_TIMEOUT_MS) {
                tui_process_in_buf(&app, true);
            }
            pthread_mutex_lock(&app.state_lock);
            if (app.turn_running) {
                app.spinner_idx = (app.spinner_idx + 1) % 10;
                app.dirty = true;
            }
            pthread_mutex_unlock(&app.state_lock);
        }

        /* Auto-submit queued prompt once previous turn finished normally */
        if (!app.quit_requested && !tui_is_running(&app) && app.queued_prompt.len > 0) {
            pthread_mutex_lock(&app.state_lock);
            bool was_cancelled = app.last_turn_was_cancelled;
            pthread_mutex_unlock(&app.state_lock);
            if (!was_cancelled && !app.approval_pending && app.modal_kind == MODAL_NONE) {
                char* next_p = strdup(app.queued_prompt.data);
                sb_clear(&app.queued_prompt);
                if (next_p && next_p[0]) {
                    tui_start_turn(&app, next_p);
                }
                free(next_p);
            }
        }

        if (app.dirty) {
            tui_render_frame(&app);
        }
    }

    pthread_mutex_lock(&app.state_lock);
    app.quit_requested = true;
    app.turn_cancel = true;
    pthread_cond_broadcast(&app.approval_cond);
    pthread_cond_broadcast(&app.user_input_cond);
    bool join_needed = app.turn_thread_valid;
    pthread_mutex_unlock(&app.state_lock);
    if (join_needed) {
        pthread_join(app.turn_thread, NULL);
    }

    g_wake_write_fd = -1;
    tui_restore_terminal();

    if (app.wake_pipe[0] >= 0) {
        close(app.wake_pipe[0]);
    }
    if (app.wake_pipe[1] >= 0) {
        close(app.wake_pipe[1]);
    }
    for (size_t i = 0; i < app.entry_count; i++) {
        sb_free(&app.entries[i].text);
        sb_free(&app.entries[i].output);
    }
    free(app.entries);
    for (int i = 0; i < app.hist_count; i++) {
        free(app.input_hist[i]);
    }
    tui_clear_at_cache(&app);
    tui_clear_pasted_chunks(&app);
    sb_free(&app.paste_buf);
    free(app.session_start_hook_ctx);
    app.session_start_hook_ctx = NULL;
    sb_free(&app.input);
    sb_free(&app.hist_draft);
    sb_free(&app.active_prompt);
    sb_free(&app.active_display_prompt);
    sb_free(&app.last_failed_prompt);
    sb_free(&app.last_failed_display_prompt);
    sb_free(&app.active_shell_cmd);
    sb_free(&app.queued_prompt);
    sb_free(&app.steer_prompt);
    sb_free(&app.ui_custom_input);
    sb_free(&app.active_asst_acc);
    sb_free(&app.feedback_input);
    sb_free(&app.modal_filter);
    free(app.modal_items);
    coding_subagent_set_event_callback(NULL, NULL);
    coding_subagent_shutdown_all();
    csilk_json_free(app.history);
    pico_undo_stack_free(&app.undo_stack);
    ai_approval_session_cache_free(&app.approval_cache);
    pthread_cond_destroy(&app.user_input_cond);
    pthread_cond_destroy(&app.approval_cond);
    pthread_mutex_destroy(&app.state_lock);
    return 0;
}

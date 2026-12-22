#include "cli/coding_tui.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/coding_context.h"
#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/coding/coding_types.h"
#include "services/ai/runtime/loop.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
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
#define ANSI_CLEAR_EOS   "\x1b[J"
#define ANSI_CLEAR_EOL   "\x1b[K"
#define ANSI_HOME        "\x1b[H"
#define ANSI_HIDE_CURSOR "\x1b[?25l"
#define ANSI_SHOW_CURSOR "\x1b[?25h"

#define TUI_MAX_INPUT_HIST 64
#define TUI_MAX_ENTRIES    512
#define TUI_TOOL_OUT_LIMIT 16384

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
/* UTF-8 display width & editing helpers                                      */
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
    wchar_t wc = 0;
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
        int cw = 0;
        size_t next = utf8_next_char(s, len, pos, &cw);
        if (next <= pos) {
            break;
        }
        w += cw;
        pos = next;
    }
    return w;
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
        size_t ncap = (vl->cap == 0) ? 128 : vl->cap * 2;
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
    const char* src = text ? text : "";
    int         pfx_w = utf8_display_width(pfx, strlen(pfx));
    int         avail = max_cols - pfx_w;
    if (avail < 4) {
        avail = 4;
    }

    if (src[0] == '\0') {
        sbuf_t b = {0};
        sb_printf(&b, "%s%s%s", sty, pfx, ANSI_RESET);
        vl_push_owned(vl, b.data ? b.data : strdup(""));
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
}

/* -------------------------------------------------------------------------- */
/* Transcript data model                                                      */
/* -------------------------------------------------------------------------- */

typedef enum {
    ENTRY_SYSTEM = 0,
    ENTRY_USER,
    ENTRY_ASSISTANT,
    ENTRY_THINKING,
    ENTRY_TOOL,
    ENTRY_DIFF,
    ENTRY_ERROR
} entry_kind_t;

typedef struct {
    entry_kind_t kind;
    char         title[128];
    char         tool_id[128];
    char         args[512];
    bool         done;
    bool         is_err;
    sbuf_t       text;
    sbuf_t       output;
} tui_entry_t;

typedef struct {
    const char* cmd;
    const char* desc;
} slash_cmd_t;

static const slash_cmd_t k_slash_cmds[] = {
    {"/help", "Show keybindings and slash commands"},
    {"/cwd ", "Switch workspace directory"},
    {"/sandbox ", "read-only | workspace-write | danger-full-access"},
    {"/approval ", "untrusted | on-request | on-failure | never"},
    {"/model ", "Override active model name"},
    {"/diff", "Display current git status and diff"},
    {"/thinking", "Toggle thinking display & reasoning mode"},
    {"/clear", "Clear conversation and session approvals"},
    {"/exit", "Quit pico-agent TUI"},
};

#define SLASH_CMD_COUNT (sizeof(k_slash_cmds) / sizeof(k_slash_cmds[0]))

/* -------------------------------------------------------------------------- */
/* Global terminal restore state (async-signal-safe flags + wake pipe)        */
/* -------------------------------------------------------------------------- */

static struct termios        g_orig_termios;
static volatile sig_atomic_t g_term_raw_active = 0;
static volatile sig_atomic_t g_resize_flag = 0;
static volatile sig_atomic_t g_fatal_sig = 0;
static int                   g_wake_write_fd = -1;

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
    const char* seq = "\x1b[?2004l\x1b[?1006l\x1b[?1000l\x1b[?25h\x1b[?1049l";
    ssize_t     r = write(STDOUT_FILENO, seq, strlen(seq));
    (void)r;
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
tui_fatal_sig_handler(int sig)
{
    g_fatal_sig = sig;
    tui_wake_from_signal();
}

/* -------------------------------------------------------------------------- */
/* TUI application state                                                      */
/* -------------------------------------------------------------------------- */

typedef struct {
    pthread_mutex_t state_lock;
    pthread_cond_t  approval_cond;

    int  wake_pipe[2];
    int  rows;
    int  cols;
    bool dirty;
    bool quit_requested;
    int  scroll_offset;
    int  last_max_scroll;
    bool show_thinking;
    bool ctrl_c_warned;

    /* Workspace & runtime settings */
    char                 workspace_root[PATH_MAX];
    char                 git_branch[128];
    char                 provider[64];
    char                 model[128];
    ai_sandbox_mode_t    sandbox;
    ai_approval_policy_t approval;
    int                  max_turns;
    bool                 enable_thinking;
    bool                 bwrap_ok;

    ai_approval_session_cache_t approval_cache;
    csilk_json_t*               history;

    /* Active turn state */
    bool          turn_running;
    pthread_t     turn_thread;
    bool          turn_thread_valid;
    volatile bool turn_cancel;
    time_t        turn_start_sec;
    int           spinner_idx;
    char          active_prompt[16384];
    sbuf_t        active_asst_acc;
    size_t        active_asst_idx;
    bool          has_active_asst;
    size_t        active_think_idx;
    bool          has_active_think;

    /* Last run stats */
    int     last_iterations;
    int     last_tool_calls;
    int     last_tokens;
    int64_t last_elapsed_ms;

    /* Pending blocking approval */
    bool                   approval_pending;
    bool                   approval_resolved;
    ai_approval_request_t  approval_req;
    ai_approval_decision_t approval_decision;
    char                   approval_feedback[512];
    int                    approval_btn_idx; /* 0=once, 1=session, 2=deny */
    bool                   approval_feedback_mode;
    sbuf_t                 feedback_input;

    /* Transcript */
    tui_entry_t* entries;
    size_t       entry_count;
    size_t       entry_cap;

    /* Input editor */
    sbuf_t input;
    size_t cursor;
    bool   in_paste;
    char*  input_hist[TUI_MAX_INPUT_HIST];
    int    hist_count;
    int    hist_pos; /* -1 = current draft */
    sbuf_t hist_draft;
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
    }
    if (app->entry_count >= app->entry_cap) {
        size_t ncap = (app->entry_cap == 0) ? 32 : app->entry_cap * 2;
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
tui_refresh_git_branch(tui_app_t* app)
{
    char* branch = NULL;
    coding_get_git_diff(app->workspace_root, &branch, NULL, NULL);
    pthread_mutex_lock(&app->state_lock);
    snprintf(app->git_branch, sizeof(app->git_branch), "%s", branch ? branch : "");
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    free(branch);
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
    sb_append(&app->active_asst_acc, chunk);
    if (!app->has_active_asst || app->active_asst_idx >= app->entry_count ||
        app->entries[app->active_asst_idx].kind != ENTRY_ASSISTANT) {
        app->active_asst_idx = tui_add_entry_locked(app, ENTRY_ASSISTANT, "Agent", "");
        app->has_active_asst = true;
    }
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
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static void
tui_on_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    pthread_mutex_lock(&app->state_lock);
    app->has_active_asst = false;
    app->has_active_think = false;
    size_t idx = tui_add_entry_locked(app, ENTRY_TOOL, name ? name : "tool", "");
    snprintf(app->entries[idx].tool_id, sizeof(app->entries[idx].tool_id), "%s", id ? id : "");
    snprintf(app->entries[idx].args, sizeof(app->entries[idx].args), "%s", args_json ? args_json : "{}");
    app->entries[idx].done = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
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
    for (size_t i = app->entry_count; i > 0; i--) {
        tui_entry_t* e = &app->entries[i - 1];
        if (e->kind == ENTRY_TOOL && call_id && strcmp(e->tool_id, call_id) == 0) {
            if (e->output.len < TUI_TOOL_OUT_LIMIT) {
                size_t rem = TUI_TOOL_OUT_LIMIT - e->output.len;
                size_t clen = strlen(chunk);
                sb_append_n(&e->output, chunk, clen < rem ? clen : rem);
            }
            app->dirty = true;
            break;
        }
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
tui_on_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    (void)name;
    tui_app_t* app = (tui_app_t*)udata;
    pthread_mutex_lock(&app->state_lock);
    for (size_t i = app->entry_count; i > 0; i--) {
        tui_entry_t* e = &app->entries[i - 1];
        if (e->kind == ENTRY_TOOL && id && strcmp(e->tool_id, id) == 0) {
            e->done = true;
            if (result_json && result_json[0]) {
                size_t rlen = strlen(result_json);
                if (strstr(result_json, "\"error\"") != NULL) {
                    e->is_err = true;
                }
                sb_clear(&e->text);
                sb_printf(&e->text, "%zu bytes", rlen);
                if (e->is_err && rlen < 240) {
                    sb_printf(&e->text, " — %s", result_json);
                }
            }
            app->dirty = true;
            break;
        }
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
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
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
tui_on_done(const ai_runtime_stats_t* stats, void* udata)
{
    tui_app_t* app = (tui_app_t*)udata;
    pthread_mutex_lock(&app->state_lock);
    if (stats) {
        app->last_iterations = stats->iterations_done;
        app->last_tool_calls = stats->tool_calls_count;
        app->last_tokens = stats->total_tokens;
        app->last_elapsed_ms = stats->elapsed_ms;
    }
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);
    tui_wake(app);
}

static void*
tui_turn_worker(void* arg)
{
    tui_app_t* app = (tui_app_t*)arg;

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    pthread_mutex_lock(&app->state_lock);
    rctx.user_id = 1;
    rctx.session_id = 0;
    rctx.enable_coding_tools = true;
    snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", app->workspace_root);
    rctx.sandbox_mode = app->sandbox;
    rctx.approval_policy = app->approval;
    rctx.approval_cache = &app->approval_cache;
    rctx.limits.max_iterations = app->max_turns > 0 ? app->max_turns : 40;
    rctx.cancel_token = &app->turn_cancel;
    if (app->provider[0]) {
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "%s", app->provider);
    }
    if (app->model[0]) {
        snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", app->model);
    }
    if (app->enable_thinking) {
        rctx.has_enable_thinking = true;
        rctx.enable_thinking = true;
    }
    csilk_json_t* umsg = csilk_json_object();
    csilk_json_add_string(umsg, "role", "user");
    csilk_json_add_string(umsg, "content", app->active_prompt);
    csilk_json_array_append(app->history, umsg);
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
        .on_done = tui_on_done,
        .on_tool_output_chunk = tui_on_tool_output_chunk,
        .on_approval_request = tui_on_approval_request,
        .on_file_diff = tui_on_file_diff,
    };

    ai_runtime_execute_stream(NULL, &rctx, &cbs, app);

    pthread_mutex_lock(&app->state_lock);
    if (app->active_asst_acc.data && app->active_asst_acc.len > 0) {
        csilk_json_t* amsg = csilk_json_object();
        csilk_json_add_string(amsg, "role", "assistant");
        csilk_json_add_string(amsg, "content", app->active_asst_acc.data);
        csilk_json_array_append(app->history, amsg);
    }
    app->turn_running = false;
    app->approval_pending = false;
    app->has_active_asst = false;
    app->has_active_think = false;
    app->dirty = true;
    pthread_mutex_unlock(&app->state_lock);

    ai_runtime_context_free(&rctx);
    tui_wake(app);
    return NULL;
}

static void
tui_start_turn(tui_app_t* app, const char* prompt)
{
    pthread_mutex_lock(&app->state_lock);
    if (app->turn_running) {
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    if (app->turn_thread_valid) {
        pthread_mutex_unlock(&app->state_lock);
        pthread_join(app->turn_thread, NULL);
        pthread_mutex_lock(&app->state_lock);
        app->turn_thread_valid = false;
    }
    snprintf(app->active_prompt, sizeof(app->active_prompt), "%s", prompt);
    tui_add_entry_locked(app, ENTRY_USER, "You", prompt);
    app->scroll_offset = 0;
    app->turn_cancel = false;
    app->turn_running = true;
    app->turn_start_sec = time(NULL);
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
}

static void
tui_handle_slash(tui_app_t* app, const char* line)
{
    if (strcmp(line, "/exit") == 0 || strcmp(line, "/quit") == 0) {
        app->quit_requested = true;
        pthread_mutex_lock(&app->state_lock);
        app->turn_cancel = true;
        pthread_cond_broadcast(&app->approval_cond);
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    if (strcmp(line, "/help") == 0) {
        sbuf_t b = {0};
        sb_append(&b, "Commands:\n");
        for (size_t i = 0; i < SLASH_CMD_COUNT; i++) {
            sb_printf(&b, "  %-12s %s\n", k_slash_cmds[i].cmd, k_slash_cmds[i].desc);
        }
        sb_append(&b,
                  "Keys:\n"
                  "  Enter        Send prompt / run command\n"
                  "  Tab          Autocomplete slash command\n"
                  "  PgUp/PgDn    Scroll transcript (also mouse wheel)\n"
                  "  Alt+Up/Down  Scroll 3 lines\n"
                  "  Up/Down      Input history\n"
                  "  Ctrl+T       Toggle thinking panel\n"
                  "  Ctrl+L       Redraw screen\n"
                  "  Ctrl+C       Cancel active turn / clear / quit\n"
                  "  Ctrl+D       Quit when input is empty");
        tui_add_system_msg(app, b.data ? b.data : "");
        sb_free(&b);
        return;
    }
    if (strcmp(line, "/clear") == 0) {
        pthread_mutex_lock(&app->state_lock);
        for (size_t i = 0; i < app->entry_count; i++) {
            sb_free(&app->entries[i].text);
            sb_free(&app->entries[i].output);
        }
        app->entry_count = 0;
        app->scroll_offset = 0;
        csilk_json_free(app->history);
        app->history = csilk_json_array();
        ai_approval_session_cache_clear(&app->approval_cache);
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Conversation and session approvals cleared.");
        pthread_mutex_unlock(&app->state_lock);
        return;
    }
    if (strncmp(line, "/cwd ", 5) == 0) {
        char next_real[PATH_MAX];
        if (realpath(line + 5, next_real)) {
            pthread_mutex_lock(&app->state_lock);
            snprintf(app->workspace_root, sizeof(app->workspace_root), "%s", next_real);
            pthread_mutex_unlock(&app->state_lock);
            tui_refresh_git_branch(app);
            char msg[PATH_MAX + 32];
            snprintf(msg, sizeof(msg), "Workspace switched to: %s", next_real);
            tui_add_system_msg(app, msg);
        } else {
            char msg[512];
            snprintf(msg, sizeof(msg), "Invalid directory: %s", line + 5);
            pthread_mutex_lock(&app->state_lock);
            tui_add_entry_locked(app, ENTRY_ERROR, "Error", msg);
            pthread_mutex_unlock(&app->state_lock);
        }
        return;
    }
    if (strncmp(line, "/sandbox ", 9) == 0) {
        ai_sandbox_mode_t m = ai_sandbox_mode_from_string(line + 9);
        pthread_mutex_lock(&app->state_lock);
        app->sandbox = m;
        pthread_mutex_unlock(&app->state_lock);
        char msg[128];
        snprintf(msg, sizeof(msg), "Sandbox mode set to: %s", ai_sandbox_mode_to_string(m));
        tui_add_system_msg(app, msg);
        return;
    }
    if (strncmp(line, "/approval ", 10) == 0) {
        ai_approval_policy_t p = ai_approval_policy_from_string(line + 10);
        pthread_mutex_lock(&app->state_lock);
        app->approval = p;
        pthread_mutex_unlock(&app->state_lock);
        char msg[128];
        snprintf(msg, sizeof(msg), "Approval policy set to: %s", ai_approval_policy_to_string(p));
        tui_add_system_msg(app, msg);
        return;
    }
    if (strncmp(line, "/model ", 7) == 0) {
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->model, sizeof(app->model), "%s", line + 7);
        pthread_mutex_unlock(&app->state_lock);
        char msg[200];
        snprintf(msg, sizeof(msg), "Model set to: %s", line + 7);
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
    if (strcmp(line, "/diff") == 0) {
        char* br = NULL;
        char* st = NULL;
        char* df = NULL;
        coding_get_git_diff(app->workspace_root, &br, &st, &df);
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->git_branch, sizeof(app->git_branch), "%s", br ? br : "");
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
    char* copy = strdup(raw);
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

    if (len == 0) {
        free(copy);
        return;
    }
    tui_push_history(app, copy);
    if (copy[0] == '/') {
        tui_handle_slash(app, copy);
    } else if (app->turn_running) {
        tui_add_system_msg(app, "Agent is still running. Press Ctrl+C to cancel first.");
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
render_diff_lines(vlines_t* vl, const char* title, const char* diff, int max_cols)
{
    char hdr[192];
    snprintf(hdr, sizeof(hdr), "┌─ Diff: %s", title && title[0] ? title : "patch");
    vl_push_wrapped(vl, "", ANSI_BOLD ANSI_CYAN, hdr, max_cols);
    if (!diff || !diff[0]) {
        return;
    }
    const char* p = diff;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        char*       line = (char*)malloc(len + 1);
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
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
}

static void
render_assistant_markdown(vlines_t* vl, const char* text, int max_cols)
{
    vl_push_wrapped(vl, "", ANSI_BOLD ANSI_GREEN, "◆ Agent", max_cols);
    if (!text || !text[0]) {
        return;
    }
    bool        in_code = false;
    const char* p = text;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        char*       line = (char*)malloc(len + 1);
        if (!line) {
            break;
        }
        memcpy(line, p, len);
        line[len] = '\0';
        if (strncmp(line, "```", 3) == 0) {
            in_code = !in_code;
            vl_push_wrapped(vl, "  ", ANSI_DIM ANSI_CYAN, line, max_cols);
        } else if (in_code) {
            vl_push_wrapped(vl, "  │ ", ANSI_WHITE, line, max_cols);
        } else if (line[0] == '#') {
            vl_push_wrapped(vl, "  ", ANSI_BOLD ANSI_CYAN, line, max_cols);
        } else {
            vl_push_wrapped(vl, "  ", "", line, max_cols);
        }
        free(line);
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
}

static void
tui_render_frame(tui_app_t* app)
{
    static const char* const k_spin[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

    pthread_mutex_lock(&app->state_lock);
    int                  rows = app->rows > 6 ? app->rows : 24;
    int                  cols = app->cols > 24 ? app->cols : 80;
    bool                 running = app->turn_running;
    bool                 ap_pending = app->approval_pending;
    bool                 ap_fb_mode = app->approval_feedback_mode;
    int                  ap_btn = app->approval_btn_idx;
    ai_approval_request_t ap_req = app->approval_req;
    time_t               turn_start = app->turn_start_sec;
    int                  spin = app->spinner_idx;
    bool                 show_think = app->show_thinking;

    const char* ws_base = strrchr(app->workspace_root, '/');
    const char* ws_disp = (ws_base && ws_base[1]) ? (ws_base + 1) : app->workspace_root;
    char header_left[512];
    snprintf(header_left,
             sizeof(header_left),
             " pico-agent TUI  %.48s%s%.24s  [%s] [%s]%s%.32s",
             ws_disp,
             app->git_branch[0] ? " git:" : "",
             app->git_branch[0] ? app->git_branch : "",
             ai_sandbox_mode_to_string(app->sandbox),
             ai_approval_policy_to_string(app->approval),
             app->model[0] ? "  " : "",
             app->model[0] ? app->model : "");

    char status_right[96];
    if (ap_pending) {
        snprintf(status_right, sizeof(status_right), " ⚠ APPROVAL ");
    } else if (running) {
        long elapsed = (long)(time(NULL) - turn_start);
        if (elapsed < 0) {
            elapsed = 0;
        }
        snprintf(status_right, sizeof(status_right), " %s %lds ", k_spin[spin % 10], elapsed);
    } else {
        snprintf(status_right, sizeof(status_right), " ● Ready ");
    }

    /* Slash command hint matching */
    int         hint_indices[8];
    int         hint_count = 0;
    const char* inp = app->input.data ? app->input.data : "";
    if (!ap_pending && inp[0] == '/' && strchr(inp, ' ') == NULL) {
        for (size_t i = 0; i < SLASH_CMD_COUNT && hint_count < 5; i++) {
            if (strncmp(k_slash_cmds[i].cmd, inp, strlen(inp)) == 0) {
                hint_indices[hint_count++] = (int)i;
            }
        }
    }

    /* Build approval overlay lines */
    vlines_t ap_lines = {0};
    if (ap_pending) {
        vl_push_wrapped(&ap_lines, "", ANSI_BOLD ANSI_YELLOW, "┌─ Approval Required ────────────────────────────────", cols);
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
            while (*dp && shown < 5) {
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
            sbuf_t fb = {0};
            sb_printf(&fb, "Deny feedback (Enter to send, Esc cancel): %s", app->feedback_input.data ? app->feedback_input.data : "");
            vl_push_wrapped(&ap_lines, "│ ", ANSI_BOLD ANSI_RED, fb.data ? fb.data : "", cols);
            sb_free(&fb);
        } else {
            sbuf_t bar = {0};
            sb_printf(&bar,
                      "%s [a] Allow once %s  %s [s] Allow session %s  %s [d] Deny %s  %s[f] Deny+feedback%s",
                      ap_btn == 0 ? ANSI_BG_SELECTED ANSI_BOLD : ANSI_DIM,
                      ANSI_RESET,
                      ap_btn == 1 ? ANSI_BG_SELECTED ANSI_BOLD : ANSI_DIM,
                      ANSI_RESET,
                      ap_btn == 2 ? ANSI_BG_SELECTED ANSI_BOLD : ANSI_DIM,
                      ANSI_RESET,
                      ANSI_DIM,
                      ANSI_RESET);
            vl_push_owned(&ap_lines, bar.data ? bar.data : strdup(""));
        }
    }

    int header_rows = 2;
    int composer_rows = 3; /* sep + prompt + footer */
    int extra_rows = (int)ap_lines.count + hint_count;
    int view_rows = rows - header_rows - composer_rows - extra_rows;
    if (view_rows < 2) {
        view_rows = 2;
    }

    /* Build transcript virtual lines */
    vlines_t vl = {0};
    for (size_t i = 0; i < app->entry_count; i++) {
        const tui_entry_t* e = &app->entries[i];
        switch (e->kind) {
        case ENTRY_USER:
            vl_push_wrapped(&vl, "› ", ANSI_BOLD ANSI_CYAN, e->text.data ? e->text.data : "", cols);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_ASSISTANT:
            render_assistant_markdown(&vl, e->text.data ? e->text.data : "", cols);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_THINKING:
            if (show_think) {
                vl_push_wrapped(&vl, "  · thinking: ", ANSI_DIM, e->text.data ? e->text.data : "", cols);
            } else {
                char sum[96];
                snprintf(sum, sizeof(sum), "  · [thinking %zu bytes — Ctrl+T to toggle]", e->text.len);
                vl_push_wrapped(&vl, "", ANSI_DIM, sum, cols);
            }
            break;
        case ENTRY_TOOL: {
            char head[768];
            snprintf(head,
                     sizeof(head),
                     "%s %s %s",
                     e->done ? (e->is_err ? "✗" : "✓") : "⟳",
                     e->title,
                     e->args);
            vl_push_wrapped(&vl,
                            "  ",
                            e->is_err ? ANSI_RED : (e->done ? ANSI_GREEN : ANSI_YELLOW),
                            head,
                            cols);
            if (e->output.data && e->output.len > 0) {
                /* Show tail of live terminal output (up to 6 lines) */
                const char* op = e->output.data;
                size_t      olen = e->output.len;
                int         nl_seen = 0;
                size_t      tail_start = olen;
                while (tail_start > 0) {
                    tail_start--;
                    if (op[tail_start] == '\n') {
                        nl_seen++;
                        if (nl_seen >= 7) {
                            tail_start++;
                            break;
                        }
                    }
                }
                vl_push_wrapped(&vl, "    │ ", ANSI_DIM, op + tail_start, cols);
            }
            if (e->done && e->text.data && e->text.len > 0) {
                vl_push_wrapped(&vl, "    → ", e->is_err ? ANSI_RED : ANSI_DIM, e->text.data, cols);
            }
            break;
        }
        case ENTRY_DIFF:
            render_diff_lines(&vl, e->title, e->text.data ? e->text.data : "", cols);
            vl_push_owned(&vl, strdup(""));
            break;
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
    if (app->scroll_offset > max_scroll) {
        app->scroll_offset = max_scroll;
    }
    if (app->scroll_offset < 0) {
        app->scroll_offset = 0;
    }
    app->last_max_scroll = max_scroll;
    int start_line = max_scroll - app->scroll_offset;

    sbuf_t frame = {0};
    sb_append(&frame, ANSI_HIDE_CURSOR ANSI_HOME);

    /* Row 1: Header bar */
    sb_append(&frame, ANSI_BG_HEADER ANSI_BOLD ANSI_WHITE);
    int left_w = utf8_display_width(header_left, strlen(header_left));
    int right_w = utf8_display_width(status_right, strlen(status_right));
    int max_left = cols - right_w;
    if (max_left < 4) {
        max_left = cols;
    }
    size_t pos = 0;
    int    printed_w = 0;
    size_t hl_len = strlen(header_left);
    while (pos < hl_len) {
        int    cw = 0;
        size_t next = utf8_next_char(header_left, hl_len, pos, &cw);
        if (printed_w + cw > max_left) {
            break;
        }
        sb_append_n(&frame, header_left + pos, next - pos);
        printed_w += cw;
        pos = next;
    }
    (void)left_w;
    for (int pad = printed_w; pad < cols - right_w; pad++) {
        sb_append_n(&frame, " ", 1);
    }
    if (ap_pending) {
        sb_append(&frame, ANSI_YELLOW);
    } else if (running) {
        sb_append(&frame, ANSI_CYAN);
    } else {
        sb_append(&frame, ANSI_GREEN);
    }
    sb_append(&frame, status_right);
    sb_append(&frame, ANSI_RESET ANSI_CLEAR_EOL "\r\n");

    /* Row 2: Separator */
    sb_append(&frame, ANSI_DIM);
    for (int i = 0; i < cols; i++) {
        sb_append(&frame, "─");
    }
    sb_append(&frame, ANSI_RESET ANSI_CLEAR_EOL "\r\n");

    /* Transcript viewport rows */
    for (int r = 0; r < view_rows; r++) {
        int idx = start_line + r;
        if (r == view_rows - 1 && app->scroll_offset > 0) {
            sb_printf(&frame,
                      ANSI_YELLOW "  [scrolled ↑ %d lines — PgDn/End to follow]" ANSI_RESET ANSI_CLEAR_EOL "\r\n",
                      app->scroll_offset);
        } else if (idx >= 0 && idx < total_lines) {
            sb_append(&frame, vl.items[idx].text ? vl.items[idx].text : "");
            sb_append(&frame, ANSI_CLEAR_EOL "\r\n");
        } else {
            sb_append(&frame, ANSI_CLEAR_EOL "\r\n");
        }
    }

    /* Approval overlay rows */
    for (size_t i = 0; i < ap_lines.count; i++) {
        sb_append(&frame, ap_lines.items[i].text ? ap_lines.items[i].text : "");
        sb_append(&frame, ANSI_CLEAR_EOL "\r\n");
    }

    /* Slash command hint rows */
    for (int i = 0; i < hint_count; i++) {
        const slash_cmd_t* sc = &k_slash_cmds[hint_indices[i]];
        sb_printf(&frame,
                  ANSI_BG_HINT "  " ANSI_CYAN "%-12s" ANSI_RESET ANSI_BG_HINT ANSI_DIM " %s" ANSI_RESET ANSI_CLEAR_EOL "\r\n",
                  sc->cmd,
                  sc->desc);
    }

    /* Composer separator */
    sb_append(&frame, ANSI_DIM);
    for (int i = 0; i < cols; i++) {
        sb_append(&frame, "─");
    }
    sb_append(&frame, ANSI_RESET ANSI_CLEAR_EOL "\r\n");

    /* Composer prompt line (compute horizontal viewport around cursor) */
    const char* prompt_pfx = ap_pending ? "approval> " : "pico> ";
    int         pfx_w = (int)strlen(prompt_pfx);
    int         avail = cols - pfx_w - 1;
    if (avail < 8) {
        avail = 8;
    }
    const char* buf = app->input.data ? app->input.data : "";
    size_t      blen = app->input.len;
    size_t      cur = app->cursor <= blen ? app->cursor : blen;

    size_t vis_start = 0;
    int    cur_col_from_start = utf8_display_width(buf, cur);
    while (cur_col_from_start - utf8_display_width(buf, vis_start) >= avail) {
        vis_start = utf8_next_char(buf, blen, vis_start, NULL);
    }
    size_t vis_end = vis_start;
    int    vis_w = 0;
    while (vis_end < blen) {
        int    cw = 0;
        size_t next = utf8_next_char(buf, blen, vis_end, &cw);
        if (vis_w + cw > avail) {
            break;
        }
        vis_w += cw;
        vis_end = next;
    }

    sb_printf(&frame, ANSI_BOLD ANSI_CYAN "%s" ANSI_RESET, prompt_pfx);
    sb_append_n(&frame, buf + vis_start, vis_end - vis_start);
    sb_append(&frame, ANSI_CLEAR_EOL "\r\n");

    /* Footer */
    char footer[256];
    if (app->ctrl_c_warned) {
        snprintf(footer, sizeof(footer), " Press Ctrl+C again or Ctrl+D to exit");
    } else if (ap_pending) {
        snprintf(footer, sizeof(footer), " a: allow once  s: allow session  d: deny  f: feedback  Tab/←/→: select");
    } else if (app->last_tokens > 0 || app->last_tool_calls > 0) {
        snprintf(footer,
                 sizeof(footer),
                 " /help  PgUp/PgDn scroll  Ctrl+T think  Ctrl+C %s  | last: %d iter · %d tools · %d tok",
                 running ? "cancel" : "quit",
                 app->last_iterations,
                 app->last_tool_calls,
                 app->last_tokens);
    } else {
        snprintf(footer,
                 sizeof(footer),
                 " /help  Tab complete  PgUp/PgDn scroll  Ctrl+T think  Ctrl+C %s  Ctrl+D exit",
                 running ? "cancel" : "quit");
    }
    sb_append(&frame, ANSI_DIM);
    sb_append(&frame, footer);
    sb_append(&frame, ANSI_RESET ANSI_CLEAR_EOL);

    /* Position cursor inside composer line */
    int cursor_row = rows - 1;
    int cursor_col = pfx_w + utf8_display_width(buf + vis_start, cur > vis_start ? cur - vis_start : 0) + 1;
    if (cursor_col > cols) {
        cursor_col = cols;
    }
    if (!ap_pending) {
        sb_printf(&frame, "\x1b[%d;%dH%s", cursor_row, cursor_col, ANSI_SHOW_CURSOR);
    } else if (ap_fb_mode) {
        sb_printf(&frame, "\x1b[%d;%dH%s", cursor_row - 1, cols, ANSI_SHOW_CURSOR);
    }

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
    app->dirty = true;
}

static void
tui_autocomplete_slash(tui_app_t* app)
{
    const char* inp = app->input.data ? app->input.data : "";
    if (inp[0] != '/' || strchr(inp, ' ') != NULL) {
        return;
    }
    for (size_t i = 0; i < SLASH_CMD_COUNT; i++) {
        if (strncmp(k_slash_cmds[i].cmd, inp, strlen(inp)) == 0) {
            sb_clear(&app->input);
            sb_append(&app->input, k_slash_cmds[i].cmd);
            app->cursor = app->input.len;
            app->dirty = true;
            return;
        }
    }
}

static void
tui_handle_input_buf(tui_app_t* app, const char* buf, size_t n)
{
    size_t i = 0;
    while (i < n && !app->quit_requested) {
        unsigned char c = (unsigned char)buf[i];

        pthread_mutex_lock(&app->state_lock);
        bool ap_pending = app->approval_pending;
        bool ap_fb = app->approval_feedback_mode;
        int  ap_btn = app->approval_btn_idx;
        pthread_mutex_unlock(&app->state_lock);

        /* Approval feedback text entry */
        if (ap_pending && ap_fb) {
            if (c == '\x1b') {
                pthread_mutex_lock(&app->state_lock);
                app->approval_feedback_mode = false;
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
                i++;
                continue;
            }
            if (c == '\r' || c == '\n') {
                char fb[512] = {0};
                pthread_mutex_lock(&app->state_lock);
                if (app->feedback_input.data) {
                    snprintf(fb, sizeof(fb), "%s", app->feedback_input.data);
                }
                pthread_mutex_unlock(&app->state_lock);
                tui_resolve_approval(app, AI_APPROVAL_DENY, fb);
                i++;
                continue;
            }
            if (c == 0x7f || c == 0x08) {
                pthread_mutex_lock(&app->state_lock);
                if (app->feedback_input.len > 0 && app->feedback_input.data) {
                    size_t p = utf8_prev_char(app->feedback_input.data, app->feedback_input.len);
                    app->feedback_input.data[p] = '\0';
                    app->feedback_input.len = p;
                    app->dirty = true;
                }
                pthread_mutex_unlock(&app->state_lock);
                i++;
                continue;
            }
            if (c >= 0x20) {
                size_t next = utf8_next_char(buf, n, i, NULL);
                pthread_mutex_lock(&app->state_lock);
                sb_append_n(&app->feedback_input, buf + i, next - i);
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
                i = next;
                continue;
            }
            i++;
            continue;
        }

        /* Approval overlay shortcuts */
        if (ap_pending) {
            if (c == 'a' || c == 'A' || c == 'y' || c == 'Y') {
                tui_resolve_approval(app, AI_APPROVAL_ALLOW_ONCE, "");
                i++;
                continue;
            }
            if (c == 's' || c == 'S') {
                tui_resolve_approval(app, AI_APPROVAL_ALLOW_SESSION, "");
                i++;
                continue;
            }
            if (c == 'd' || c == 'D' || c == 'n' || c == 'N') {
                tui_resolve_approval(app, AI_APPROVAL_DENY, "Denied by user");
                i++;
                continue;
            }
            if (c == 'f' || c == 'F') {
                pthread_mutex_lock(&app->state_lock);
                app->approval_feedback_mode = true;
                sb_clear(&app->feedback_input);
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
                i++;
                continue;
            }
            if (c == '\t') {
                pthread_mutex_lock(&app->state_lock);
                app->approval_btn_idx = (ap_btn + 1) % 3;
                app->dirty = true;
                pthread_mutex_unlock(&app->state_lock);
                i++;
                continue;
            }
            if (c == '\r' || c == '\n') {
                ai_approval_decision_t dec =
                    ap_btn == 0 ? AI_APPROVAL_ALLOW_ONCE
                                : (ap_btn == 1 ? AI_APPROVAL_ALLOW_SESSION : AI_APPROVAL_DENY);
                tui_resolve_approval(app, dec, dec == AI_APPROVAL_DENY ? "Denied by user" : "");
                i++;
                continue;
            }
            if (c == 0x03) { /* Ctrl+C cancels turn */
                pthread_mutex_lock(&app->state_lock);
                app->turn_cancel = true;
                pthread_cond_broadcast(&app->approval_cond);
                pthread_mutex_unlock(&app->state_lock);
                i++;
                continue;
            }
            if (c == '\x1b' && i + 2 < n && buf[i + 1] == '[') {
                char code = buf[i + 2];
                if (code == 'C') {
                    pthread_mutex_lock(&app->state_lock);
                    app->approval_btn_idx = (ap_btn + 1) % 3;
                    app->dirty = true;
                    pthread_mutex_unlock(&app->state_lock);
                } else if (code == 'D') {
                    pthread_mutex_lock(&app->state_lock);
                    app->approval_btn_idx = (ap_btn + 2) % 3;
                    app->dirty = true;
                    pthread_mutex_unlock(&app->state_lock);
                }
                i += 3;
                continue;
            }
            i++;
            continue;
        }

        /* Escape sequences */
        if (c == '\x1b') {
            if (i + 1 >= n) {
                i++;
                continue;
            }
            if (buf[i + 1] == '[') {
                /* Bracketed paste start/end */
                if (i + 6 <= n && memcmp(buf + i, "\x1b[200~", 6) == 0) {
                    app->in_paste = true;
                    i += 6;
                    continue;
                }
                if (i + 6 <= n && memcmp(buf + i, "\x1b[201~", 6) == 0) {
                    app->in_paste = false;
                    i += 6;
                    continue;
                }
                /* SGR mouse wheel: \x1b[<btn;x;yM */
                if (i + 2 < n && buf[i + 2] == '<') {
                    int    btn = 0;
                    size_t j = i + 3;
                    while (j < n && isdigit((unsigned char)buf[j])) {
                        btn = btn * 10 + (buf[j] - '0');
                        j++;
                    }
                    while (j < n && buf[j] != 'M' && buf[j] != 'm') {
                        j++;
                    }
                    if (j < n) {
                        if (btn == 64) {
                            tui_scroll_by(app, 3);
                        } else if (btn == 65) {
                            tui_scroll_by(app, -3);
                        }
                        i = j + 1;
                        continue;
                    }
                }
                /* CSI sequences */
                size_t j = i + 2;
                while (j < n && ((unsigned char)buf[j] < 0x40 || (unsigned char)buf[j] > 0x7e)) {
                    j++;
                }
                if (j < n) {
                    char final = buf[j];
                    if (final == 'A' && j == i + 2) {
                        tui_history_move(app, -1);
                    } else if (final == 'B' && j == i + 2) {
                        tui_history_move(app, 1);
                    } else if (final == 'A' && strstr(buf + i, ";3A") != NULL) {
                        tui_scroll_by(app, 3);
                    } else if (final == 'B' && strstr(buf + i, ";3B") != NULL) {
                        tui_scroll_by(app, -3);
                    } else if (final == 'C') {
                        if (app->input.data && app->cursor < app->input.len) {
                            app->cursor = utf8_next_char(app->input.data, app->input.len, app->cursor, NULL);
                            app->dirty = true;
                        }
                    } else if (final == 'D') {
                        if (app->input.data && app->cursor > 0) {
                            app->cursor = utf8_prev_char(app->input.data, app->cursor);
                            app->dirty = true;
                        }
                    } else if (final == 'H') {
                        app->cursor = 0;
                        app->dirty = true;
                    } else if (final == 'F') {
                        app->cursor = app->input.len;
                        app->dirty = true;
                    } else if (final == '~') {
                        int num = atoi(buf + i + 2);
                        if (num == 3) {
                            tui_delete_curr_char(app);
                        } else if (num == 5) {
                            tui_scroll_by(app, app->rows > 10 ? app->rows - 8 : 5);
                        } else if (num == 6) {
                            tui_scroll_by(app, -(app->rows > 10 ? app->rows - 8 : 5));
                        } else if (num == 1 || num == 7) {
                            if (app->input.len == 0) {
                                tui_scroll_by(app, app->last_max_scroll);
                            } else {
                                app->cursor = 0;
                            }
                            app->dirty = true;
                        } else if (num == 4 || num == 8) {
                            if (app->input.len == 0) {
                                pthread_mutex_lock(&app->state_lock);
                                app->scroll_offset = 0;
                                app->dirty = true;
                                pthread_mutex_unlock(&app->state_lock);
                            } else {
                                app->cursor = app->input.len;
                            }
                            app->dirty = true;
                        }
                    }
                    i = j + 1;
                    continue;
                }
            } else if (buf[i + 1] == 'O' && i + 2 < n) {
                char code = buf[i + 2];
                if (code == 'H') {
                    app->cursor = 0;
                    app->dirty = true;
                } else if (code == 'F') {
                    app->cursor = app->input.len;
                    app->dirty = true;
                }
                i += 3;
                continue;
            }
            i += 2;
            continue;
        }

        if (app->in_paste) {
            if (c == '\r' || c == '\n') {
                tui_insert_bytes(app, " ", 1);
            } else {
                size_t next = utf8_next_char(buf, n, i, NULL);
                tui_insert_bytes(app, buf + i, next - i);
                i = next;
                continue;
            }
            i++;
            continue;
        }

        if (c == '\r' || c == '\n') {
            tui_submit_input(app);
            i++;
        } else if (c == 0x03) { /* Ctrl+C */
            pthread_mutex_lock(&app->state_lock);
            bool running = app->turn_running;
            if (running) {
                app->turn_cancel = true;
                pthread_cond_broadcast(&app->approval_cond);
                tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Cancelling active turn...");
            }
            pthread_mutex_unlock(&app->state_lock);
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
            i++;
        } else if (c == 0x04) { /* Ctrl+D */
            if (app->input.len == 0) {
                app->quit_requested = true;
                pthread_mutex_lock(&app->state_lock);
                app->turn_cancel = true;
                pthread_cond_broadcast(&app->approval_cond);
                pthread_mutex_unlock(&app->state_lock);
            } else {
                tui_delete_curr_char(app);
            }
            i++;
        } else if (c == 0x0c) { /* Ctrl+L */
            app->dirty = true;
            i++;
        } else if (c == 0x14) { /* Ctrl+T */
            pthread_mutex_lock(&app->state_lock);
            app->show_thinking = !app->show_thinking;
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
            i++;
        } else if (c == 0x01) { /* Ctrl+A */
            app->cursor = 0;
            app->dirty = true;
            i++;
        } else if (c == 0x05) { /* Ctrl+E */
            app->cursor = app->input.len;
            app->dirty = true;
            i++;
        } else if (c == 0x15) { /* Ctrl+U */
            if (app->input.data && app->cursor > 0) {
                memmove(app->input.data, app->input.data + app->cursor, app->input.len - app->cursor + 1);
                app->input.len -= app->cursor;
                app->cursor = 0;
                app->dirty = true;
            }
            i++;
        } else if (c == 0x0b) { /* Ctrl+K */
            if (app->input.data) {
                app->input.data[app->cursor] = '\0';
                app->input.len = app->cursor;
                app->dirty = true;
            }
            i++;
        } else if (c == 0x17) { /* Ctrl+W */
            if (app->input.data && app->cursor > 0) {
                size_t p = app->cursor;
                while (p > 0 && app->input.data[p - 1] == ' ') {
                    p--;
                }
                while (p > 0 && app->input.data[p - 1] != ' ') {
                    p = utf8_prev_char(app->input.data, p);
                }
                memmove(app->input.data + p, app->input.data + app->cursor, app->input.len - app->cursor + 1);
                app->input.len -= (app->cursor - p);
                app->cursor = p;
                app->dirty = true;
            }
            i++;
        } else if (c == '\t') {
            tui_autocomplete_slash(app);
            i++;
        } else if (c == 0x7f || c == 0x08) {
            tui_delete_prev_char(app);
            i++;
        } else if (c >= 0x20) {
            size_t next = utf8_next_char(buf, n, i, NULL);
            tui_insert_bytes(app, buf + i, next - i);
            i = next;
        } else {
            i++;
        }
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
    ai_approval_session_cache_init(&app.approval_cache);
    app.history = csilk_json_array();

    snprintf(app.workspace_root, sizeof(app.workspace_root), "%s", opts->workspace_root);
    app.sandbox = opts->sandbox;
    app.approval = opts->approval;
    app.max_turns = opts->max_turns > 0 ? opts->max_turns : 40;
    app.enable_thinking = opts->enable_thinking;
    app.show_thinking = opts->enable_thinking;
    app.bwrap_ok = coding_bwrap_available();
    if (opts->provider) {
        snprintf(app.provider, sizeof(app.provider), "%s", opts->provider);
    }
    if (opts->model) {
        snprintf(app.model, sizeof(app.model), "%s", opts->model);
    } else {
        ai_config_t* cfg = ai_config_acquire();
        if (cfg && cfg->default_model[0]) {
            snprintf(app.model, sizeof(app.model), "%s", cfg->default_model);
        }
        if (cfg) {
            ai_config_release(cfg);
        }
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

    /* Enter raw mode + alternate screen */
    struct termios raw = g_orig_termios;
    raw.c_iflag &= ~(unsigned long)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    raw.c_oflag &= ~(unsigned long)OPOST;
    raw.c_lflag &= ~(unsigned long)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    raw.c_cflag &= ~(unsigned long)(CSIZE | PARENB);
    raw.c_cflag |= CS8;
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;

    atexit(tui_restore_terminal);
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == 0) {
        g_term_raw_active = 1;
        const char* enter = "\x1b[?1049h\x1b[?1000h\x1b[?1006h\x1b[?2004h";
        ssize_t     r = write(STDOUT_FILENO, enter, strlen(enter));
        (void)r;
    }

    g_fatal_sig = 0;
    g_resize_flag = 0;
    struct sigaction sa_winch;
    memset(&sa_winch, 0, sizeof(sa_winch));
    sa_winch.sa_handler = tui_sigwinch_handler;
    sigemptyset(&sa_winch.sa_mask);
    sigaction(SIGWINCH, &sa_winch, NULL);

    struct sigaction sa_term;
    memset(&sa_term, 0, sizeof(sa_term));
    sa_term.sa_handler = tui_fatal_sig_handler;
    sigemptyset(&sa_term.sa_mask);
    sigaction(SIGTERM, &sa_term, NULL);
    sigaction(SIGHUP, &sa_term, NULL);

    tui_refresh_git_branch(&app);
    tui_update_winsize(&app);

    char welcome[320];
    snprintf(welcome,
             sizeof(welcome),
             "Welcome to pico-agent TUI (sandbox: %s/%s, approval: %s). Type a task or /help.",
             ai_sandbox_mode_to_string(app.sandbox),
             app.bwrap_ok ? "bwrap" : "direct",
             ai_approval_policy_to_string(app.approval));
    tui_add_system_msg(&app, welcome);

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

        int prc = poll(pfds, nfds, 100);
        if (g_fatal_sig) {
            break;
        }
        if (g_resize_flag) {
            g_resize_flag = 0;
            tui_update_winsize(&app);
        }
        if (prc > 0 && wake_idx >= 0 && (pfds[wake_idx].revents & POLLIN)) {
            char drain[64];
            while (read(app.wake_pipe[0], drain, sizeof(drain)) > 0) {
            }
        }
        if (prc > 0 && (pfds[0].revents & POLLIN)) {
            char    ibuf[1024];
            ssize_t n = read(STDIN_FILENO, ibuf, sizeof(ibuf));
            if (n > 0) {
                tui_handle_input_buf(&app, ibuf, (size_t)n);
            }
        } else if (prc == 0) {
            pthread_mutex_lock(&app.state_lock);
            if (app.turn_running) {
                app.spinner_idx = (app.spinner_idx + 1) % 10;
                app.dirty = true;
            }
            pthread_mutex_unlock(&app.state_lock);
        }

        if (app.dirty) {
            tui_render_frame(&app);
        }
    }

    /* Stop any running worker cleanly before restoring terminal */
    pthread_mutex_lock(&app.state_lock);
    app.quit_requested = true;
    app.turn_cancel = true;
    pthread_cond_broadcast(&app.approval_cond);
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
    sb_free(&app.input);
    sb_free(&app.hist_draft);
    sb_free(&app.active_asst_acc);
    sb_free(&app.feedback_input);
    csilk_json_free(app.history);
    ai_approval_session_cache_free(&app.approval_cache);
    pthread_cond_destroy(&app.approval_cond);
    pthread_mutex_destroy(&app.state_lock);
    return 0;
}

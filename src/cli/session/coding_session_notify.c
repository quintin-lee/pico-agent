/**
 * @file coding_session_notify.c
 * @brief Smart turn-finished notification (JeikCode notify.rs port).
 *
 * Terminal-native notification protocols with a focus gate and a bell
 * fallback. Focus state is fed by the TUI input decoder (DEC 1004); when
 * unknown, the native protocol is still attempted because most terminals
 * suppress notifications for focused windows themselves.
 */
#include "cli/session/coding_session_notify.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

typedef enum {
    NT_NONE = 0,
    NT_KITTY,
    NT_WEZTERM,
    NT_GHOSTTY,
    NT_ITERM2,
} nt_app_t;

static pthread_mutex_t s_nt_lock = PTHREAD_MUTEX_INITIALIZER;
static int             s_nt_focus = -1; /* 1=focused, 0=unfocused, -1=unknown */

void
pico_cli_notify_set_focus(int focused)
{
    pthread_mutex_lock(&s_nt_lock);
    s_nt_focus = focused;
    pthread_mutex_unlock(&s_nt_lock);
}

int
pico_cli_notify_get_focus(void)
{
    pthread_mutex_lock(&s_nt_lock);
    int f = s_nt_focus;
    pthread_mutex_unlock(&s_nt_lock);
    return f;
}

static nt_app_t
nt_detect_app(void)
{
    if (getenv("KITTY_WINDOW_ID")) {
        return NT_KITTY;
    }
    if (getenv("WEZTERM_PANE")) {
        return NT_WEZTERM;
    }
    const char* tp = getenv("TERM_PROGRAM");
    if (tp) {
        if (strcasecmp(tp, "wezterm") == 0) {
            return NT_WEZTERM;
        }
        if (strcasecmp(tp, "ghostty") == 0) {
            return NT_GHOSTTY;
        }
        if (strcmp(tp, "iTerm.app") == 0 || strcasecmp(tp, "iTerm2") == 0) {
            return NT_ITERM2;
        }
    }
    return NT_NONE;
}

/* Strip control characters and cap length so a malicious/oversized last
 * message can never inject escapes into the notification stream. */
static void
nt_sanitize(char* out, size_t cap, const char* in)
{
    if (!out || cap == 0) {
        return;
    }
    if (!in) {
        out[0] = '\0';
        return;
    }
    size_t w = 0;
    for (size_t i = 0; in[i] && w + 1 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c < 0x20 && c != '\t') {
            continue; /* drop control chars incl. ESC/newline */
        }
        out[w++] = (char)c;
    }
    out[w] = '\0';
}

static bool
nt_write_all(int fd, const char* s)
{
    size_t len = strlen(s);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, s + off, len - off);
        if (n <= 0) {
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

/* -------------------------------------------------------------------------- */
/* Pure text-building seams (testable without any fd redirection)             */
/* -------------------------------------------------------------------------- */

/* Build the notification title for a turn status. */
void
pico_cli_notify_build_title(char* out, size_t cap, const char* status)
{
    if (!out || cap == 0) {
        return;
    }
    if (status && strcmp(status, "error") == 0) {
        snprintf(out, cap, "pico-agent: turn failed");
    } else if (status && strcmp(status, "cancelled") == 0) {
        snprintf(out, cap, "pico-agent: turn cancelled");
    } else {
        snprintf(out, cap, "pico-agent: turn complete");
    }
}

/* Build the notification body (duration / tool calls / tokens). */
void
pico_cli_notify_build_body(char* out, size_t cap, long duration_ms, int tool_calls, long total_tokens)
{
    if (!out || cap == 0) {
        return;
    }
    snprintf(out, cap, "%ldms, %d tool calls, %ld tokens", duration_ms, tool_calls, total_tokens);
}

/* Build the terminal notification escape sequence for a detected terminal.
 * Returns the number of bytes written to `out` (excluding NUL), or 0 when the
 * terminal is not supported. `app` selects the protocol. */
size_t
pico_cli_notify_build_sequence(char*          out,
                               size_t          cap,
                               int             app,
                               const char*     title,
                               const char*     body)
{
    if (!out || cap == 0 || !title || !body) {
        return 0;
    }
    char st[128];
    char bd[384];
    nt_sanitize(st, sizeof(st), title);
    nt_sanitize(bd, sizeof(bd), body);

    if (app == 1) { /* NT_KITTY */
        int n = snprintf(out,
                         cap,
                         "\x1b]99;i=pico-agent:o=unfocused:d=0;%s\x1b\\\x1b]99;i=pico-agent:p=body;%s\x1b\\",
                         st,
                         bd);
        return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
    }
    if (app == 2 || app == 3) { /* NT_WEZTERM / NT_GHOSTTY: OSC 777 */
        for (char* p = st; *p; p++) {
            if (*p == ';') {
                *p = ':';
            }
        }
        for (char* p = bd; *p; p++) {
            if (*p == ';') {
                *p = ':';
            }
        }
        int n = snprintf(out, cap, "\x1b]777;notify;%s;%s\x1b\\", st, bd);
        return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
    }
    if (app == 4) { /* NT_ITERM2: OSC 9 */
        char payload[640]; /* st[128] + ": " + bd[384] + NUL fits */
        if (st[0] && bd[0]) {
            snprintf(payload, sizeof(payload), "%s: %s", st, bd);
        } else if (st[0]) {
            snprintf(payload, sizeof(payload), "%s", st);
        } else if (bd[0]) {
            snprintf(payload, sizeof(payload), "%s", bd);
        } else {
            snprintf(payload, sizeof(payload), "pico-agent");
        }
        int n = snprintf(out, cap, "\x1b]9;%s\x1b\\", payload);
        return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
    }
    return 0;
}

/* Pure text-building seams above are the single source of truth for the
 * notification content; delivery goes through nt_write_all + nt_emit_bell. */

static bool
nt_emit_bell(int out_fd)
{
    if (isatty(out_fd) && nt_write_all(out_fd, "\x07")) {
        return true;
    }
    return isatty(STDERR_FILENO) && nt_write_all(STDERR_FILENO, "\x07");
}

bool
pico_cli_notify_turn_finished(long      duration_ms,
                              long      min_duration_ms,
                              int       tool_calls,
                              long      total_tokens,
                              const char* status,
                              int       out_fd)
{
    /* JeikCode gating: very short turns never notify (avoids bell spam). */
    if (min_duration_ms > 0 && duration_ms < min_duration_ms) {
        return false;
    }

    char title[128];
    char body[384];
    pico_cli_notify_build_title(title, sizeof(title), status);
    pico_cli_notify_build_body(body, sizeof(body), duration_ms, tool_calls, total_tokens);

    /* Build the protocol escape sequence via the testable seam, then deliver
     * it to the target fd. */
    char seq[1024];
    size_t seq_len = pico_cli_notify_build_sequence(seq, sizeof(seq), (int)nt_detect_app(), title, body);
    bool   delivered = (seq_len > 0) && nt_write_all(out_fd, seq);

    if (!delivered) {
        /* Bell fallback. When focus is known-focused we still ring: the TUI
         * owns the enable_bell gate, and this module is only called from a
         * deliberate turn-finished path. */
        delivered = nt_emit_bell(out_fd);
    }
    return delivered;
}
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Smart turn-finished notification (JeikCode notify.rs port).
 *
 * Delivers a best-effort "turn complete" notification through the terminal's
 * native notification protocol when the terminal is NOT focused, so long
 * coding tasks can ping the user without stealing attention:
 *
 * - Kitty:      OSC 99 with `o=unfocused` visibility
 * - WezTerm:    OSC 777 notify
 * - Ghostty:    OSC 777 notify
 * - iTerm2:     OSC 9 notify
 * - otherwise:  terminal bell fallback (stdout, then stderr)
 *
 * Focus state is tracked by the TUI input decoder (DEC 1004 focus events);
 * when focus is UNKNOWN (e.g. non-TUI exec runs) the native protocol is still
 * attempted because most terminals ignore notifications for focused windows.
 *
 * Gating mirrors JeikCode: turns shorter than `min_duration_ms` are skipped
 * entirely (no bell, no protocol write).
 */

/** @brief Mark terminal focus state: 1=focused, 0=unfocused, -1=unknown. */
void pico_cli_notify_set_focus(int focused);

/** @brief Current focus state: 1/0/-1 as above. */
int pico_cli_notify_get_focus(void);

/**
 * @brief Emit a turn-finished notification.
 *
 * @param duration_ms    wall-clock turn duration (gating: < min_duration_ms skips)
 * @param min_duration_ms minimum duration before any notification is emitted
 * @param tool_calls     number of tool calls in the turn (body detail)
 * @param total_tokens   total tokens consumed (body detail)
 * @param status         "ok" | "error" | "cancelled"
 * @param out_fd         fd to write terminal escapes to (e.g. STDOUT_FILENO);
 *                       falls back to stderr for the bell when not a tty
 * @return true when a notification channel actually delivered something
 */
bool pico_cli_notify_turn_finished(long      duration_ms,
                                   long      min_duration_ms,
                                   int       tool_calls,
                                   long      total_tokens,
                                   const char* status,
                                   int       out_fd);

/* -------------------------------------------------------------------------- */
/* Pure text-building seams (testable without any fd redirection)             */
/* -------------------------------------------------------------------------- */

/** @brief Build the notification title for a turn status ("ok"/"error"/"cancelled"). */
void pico_cli_notify_build_title(char* out, size_t cap, const char* status);

/** @brief Build the notification body (duration / tool calls / tokens). */
void pico_cli_notify_build_body(char* out, size_t cap, long duration_ms, int tool_calls,
                                long total_tokens);

/**
 * @brief Build the terminal notification escape sequence for a terminal-app
 *        code (1=kitty, 2=wezterm, 3=ghostty, 4=iterm2). Returns bytes written
 *        to `out` (excluding NUL), or 0 when unsupported. Title/body are
 *        sanitized (control chars stripped) before embedding.
 */
size_t pico_cli_notify_build_sequence(char* out, size_t cap, int app, const char* title,
                                      const char* body);

#ifdef __cplusplus
}
#endif
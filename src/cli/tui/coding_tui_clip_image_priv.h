#pragma once

/**
 * @file coding_tui_clip_image_priv.h
 * @brief Internal API between coding_tui_clipboard_image.c (attachment
 *        lifecycle) and coding_tui_clip_image_fetch.c (platform clipboard
 *        capture), split from the original translation unit for file size.
 */

#include <stddef.h>

/** Platform-specific clipboard image reader command, or NULL when unsupported. */
const char* tui_clip_image_select_cmd(void);

/** Run cmd and capture up to max_bytes of stdout within timeout_ms.
 *  Returns a malloc'd NUL-terminated buffer or NULL; *out_err (optional) gets
 *  a strdup'd diagnostic on failure. Never blocks past timeout_ms. */
char* tui_clip_image_capture(const char* cmd, size_t max_bytes, int timeout_ms, char** out_err);

#pragma once

#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

bool coding_sandbox_resolve_git_dir_for_root(const char* root_real,
                                             char*       out_git_dir,
                                             size_t      dir_cap,
                                             char*       out_common_dir,
                                             size_t      common_cap);

size_t coding_sandbox_canonicalize_extra_dirs(const char* const* extra_dirs,
                                              size_t             extra_count,
                                              char               out_real[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX]);

/* -------------------------------------------------------------------------- */
/* Shell output capture (coding_shell_capture.c)                               */
/* -------------------------------------------------------------------------- */

/** Head/tail capture with disk spill for oversized output (opaque).
 *  Embedders declare a byte buffer of STREAM_CAPTURE_ALIGN_SIZE and cast;
 *  the defining TU (coding_shell_capture.c) fixes the real layout. */
#define STREAM_CAPTURE_ALIGN_SIZE 512

typedef struct stream_capture stream_capture_t;

void             shell_capture_init(stream_capture_t* cap);
void             shell_capture_append(stream_capture_t* cap, const char* data, size_t len);
/** Returns a heap string (head + truncation marker + tail); caller frees. */
char*            shell_capture_finalize(stream_capture_t* cap);
/** Path of the spill file when truncated, else NULL (borrowed, do not free). */
char*            shell_capture_spill_path(const stream_capture_t* cap);
/** Whether the capture overflowed the inline budget (truncation happened). */
bool             shell_capture_was_truncated(const stream_capture_t* cap);
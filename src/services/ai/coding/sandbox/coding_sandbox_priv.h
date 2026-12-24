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

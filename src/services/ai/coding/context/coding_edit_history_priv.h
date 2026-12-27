#pragma once
#include <stdbool.h>
#include <stddef.h>

/* Internal line-based 3-way merge used by edit history rebase. */
bool coding_edit_history_merge3(const char* base,
                                size_t      base_len,
                                const char* local,
                                size_t      local_len,
                                const char* theirs,
                                size_t      theirs_len,
                                char**      out,
                                size_t*     out_len);

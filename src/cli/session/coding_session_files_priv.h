#pragma once

#include <stddef.h>
#include <string.h>

static inline const char*
coding_session_files_priv_rel_from_root(const char* root_real, const char* full)
{
    size_t rlen = strlen(root_real);
    if (strncmp(full, root_real, rlen) == 0) {
        if (full[rlen] == '/') {
            return full + rlen + 1;
        }
        if (full[rlen] == '\0') {
            return ".";
        }
    }
    return full;
}

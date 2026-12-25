#pragma once

#include "cli/session/coding_session_priv.h"

#include <stdbool.h>
#include <stddef.h>

void coding_session_undo_priv_turn_free(pico_undo_turn_t* t);

bool coding_session_undo_priv_git_is_valid_sha40(const char* s);

bool coding_session_undo_priv_git_capture_ghost_tree(
    const char* workspace_root, char* out_sha, size_t sha_cap);

int coding_session_undo_priv_git_restore_ghost_tree(const char* workspace_root,
                                                    const char* ghost_tree,
                                                    char*       summary_buf,
                                                    size_t      summary_cap);

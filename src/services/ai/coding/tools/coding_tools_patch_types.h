/**
 * @file coding_tools_patch_types.h
 * @brief Shared codex-patch operation type for the apply_patch translation-unit
 *        split (parser + validate in coding_tools_patch.c, commit + report in
 *        coding_tools_patch_commit.c). File-size split only; no behavior change.
 */
#pragma once

#include "services/ai/coding/context/coding_file_encoding.h"
#include "services/ai/coding/tools/coding_tools_diff_priv.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    CODEX_OP_ADD = 1,
    CODEX_OP_DELETE = 2,
    CODEX_OP_UPDATE = 3,
} codex_op_kind_t;

typedef struct {
    codex_op_kind_t kind;
    char*           path;
    char*           move_to;
    char            resolved[PATH_MAX];
    char            move_resolved[PATH_MAX];
    bool            has_move;
    coding_diff_line_vec_t      body;
    char*           orig_content;
    char*           new_content;
    size_t          new_len;
    char*           write_content;
    size_t          write_len;
    coding_file_encoding_t encoding;
    char*           diff;
    int             added;
    int             removed;
    bool            failed;
    bool            rebased;
    char            error[512];
} codex_file_op_t;

void codex_ops_free(codex_file_op_t* ops, size_t count);
bool codex_op_fail(codex_file_op_t* op, const char* msg);
bool codex_op_encode_write(codex_file_op_t* op, char* err, size_t err_cap);

/** Phase B (coding_tools_patch_commit.c): commit validated ops and build the
 *  tool result; takes ownership of ops and frees them on every path. */
char* codex_patch_commit(const ai_tool_context_t* ctx,
                         codex_file_op_t*         ops,
                         size_t                   op_count,
                         bool                     dry_run,
                         bool                     best_effort,
                         const char*              verify_cmd,
                         int                      verify_timeout_ms);
/* coding_tools_diff.h — diff/patch engine extracted from coding_tools.c.
 *
 * coding_tools_diff.c holds the diff-preview, unified-diff application,
 * exact-substring replacement, Codex multi-file patch executor, and the
 * optional `verify`-command runner used by the apply_patch tool.
 *
 * Public entry points (declared here, defined in coding_tools_diff.c):
 *   - tb_append / tb_append_n / tb_free       — dynamic string buffer
 *   - coding_diff_generate_simple             — compact unified-diff preview
 *   - coding_diff_apply_unified               — apply classic unified-diff
 *   - coding_diff_replace_substring           — exact substring replacement
 *   - coding_apply_codex_patch                — Codex multi-file patch
 *   - coding_run_apply_patch_verify           — optional verify command
 *   - coding_rc_now_ms                        — monotonic-clock milliseconds
 *
 * Only coding_tools.c should include this header.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "services/ai/coding/coding_tools.h"
#include "services/ai/tools/context.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------ */
/* Dynamic string buffer                                                     */
/* ------------------------------------------------------------------------ */

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} tbuf_t;

void tb_append(tbuf_t* b, const char* s);
void tb_append_n(tbuf_t* b, const char* s, size_t n);
void tb_free(tbuf_t* b);

/* ------------------------------------------------------------------------ */
/* Diff / patch helpers                                                      */
/* ------------------------------------------------------------------------ */

/* Compact unified-diff preview between old/new text. Returns a malloc'd
 * string (NUL-terminated) or NULL when nothing meaningful to show.
 * `out_added` / `out_removed` are optional. */
char* coding_diff_generate_simple(
    const char* path,
    const char* old_text,
    const char* new_text,
    int*        out_added,
    int*        out_removed);

/* Apply a classic unified-diff (multi-hunk) to `text` (length `text_len`).
 * Returns a malloc'd NUL-terminated new text on success, NULL on failure
 * (hunk mismatch / context not found). */
char* coding_diff_apply_unified(
    const char* text,
    size_t      text_len,
    const char* diff,
    size_t      diff_len);

/* Replace every occurrence of `old_s` in `text` with `new_s`.
 * Returns a malloc'd string on success, NULL when no match found. */
char* coding_diff_replace_substring(
    const char* text,
    size_t      text_len,
    const char* old_s,
    const char* new_s);

/* ------------------------------------------------------------------------ */
/* Codex multi-file patch                                                    */
/* ------------------------------------------------------------------------ */

/* Execute a Codex `*** Begin Patch` / `*** End Patch` multi-file patch.
 * `best_effort` allows partial application when individual files fail
 * (collects per-file results instead of aborting). `verify_cmd` /
 * `verify_timeout_ms` are optional post-patch verification.
 * Returns a malloc'd JSON string (the result payload) or NULL. */
char* coding_apply_codex_patch(
    const ai_tool_context_t* ctx,
    const char*              patch,
    bool                    dry_run,
    bool                    best_effort,
    const char*              verify_cmd,
    int                      verify_timeout_ms);

/* ------------------------------------------------------------------------ */
/* Internal helpers (shared with coding_tools.c via this header)           */
/* ------------------------------------------------------------------------ */

int coding_diff_apply_unified_internal(
    const char* old_text,
    const char* patch,
    char**      out_new_text,
    size_t*     out_new_len,
    char*       err_buf,
    size_t      err_cap);

char* coding_diff_replace_substring_internal(
    const char* src,
    const char* old_text,
    const char* new_text,
    bool        replace_all,
    char*       err_buf,
    size_t      err_cap);

bool buffer_looks_binary(const char* buf, size_t len);
const char* make_relative_display(const char* workspace_root, const char* resolved);


/* ------------------------------------------------------------------------ */
/* apply_patch optional `verify` command runner                              */
/* ------------------------------------------------------------------------ */

/* Run `verify_cmd` in the sandbox after a successful apply_patch.
 * Appends structured fields to `res`. No-op when `verify_cmd` is NULL/empty. */
void coding_run_apply_patch_verify(
    const ai_tool_context_t* ctx,
    const char*              verify_cmd,
    int                      verify_timeout_ms,
    csilk_json_t*            res);

/* ------------------------------------------------------------------------ */
/* Monotonic-clock milliseconds (shared by run_checks / run_checks_exec)    */
/* ------------------------------------------------------------------------ */

int64_t coding_rc_now_ms(void);


/* File I/O helpers (shared with coding_tools.c) */
bool    should_skip_dir(const char* name);
char*   read_entire_file(const char* path, size_t max_bytes, size_t* out_len);
int     ensure_parent_dirs(const char* file_path);
int     write_file_atomic(const char* path, const char* content, size_t len);

#ifdef __cplusplus
}
#endif

/**
 * @file coding_tools_patch_commit.c
 * @brief apply_patch Phase B: commit validated codex file operations to disk
 *        and assemble the tool result (dry-run preview, best-effort failure
 *        reporting, optional verify command and LSP diagnostics refresh).
 *        Extracted from coding_tools_patch.c (file-size split): Phase A
 *        (parse + in-memory validation) remains in the parent TU.
 */
#include "services/ai/coding/context/coding_edit_history.h"
#include "services/ai/coding/tools/coding_tools_diff.h"
#include "services/ai/coding/tools/coding_tools_diff_priv.h"
#include "services/ai/coding/tools/coding_tools_patch_types.h"
#include "services/ai/coding/lsp/coding_lsp.h"
#include "services/ai/tools/tool_helpers.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

char*
codex_patch_commit(const ai_tool_context_t* ctx,
                   codex_file_op_t*         ops,
                   size_t                   op_count,
                   bool                     dry_run,
                   bool                     best_effort,
                   const char*              verify_cmd,
                   int                      verify_timeout_ms)
{
    char          err_buf[512] = {0};
    csilk_json_t* files_arr = csilk_json_array();
    csilk_json_t* applied_arr = csilk_json_array();
    csilk_json_t* failed_arr = csilk_json_array();
    tbuf_t        all_diff = {0};
    int           total_added = 0;
    int           total_removed = 0;
    int           applied_count = 0;
    int           failed_count = 0;
    int           rebased_count = 0;
    char          applied_resolved[16][PATH_MAX];
    size_t        applied_resolved_count = 0;

    for (size_t i = 0; i < op_count; i++) {
        codex_file_op_t* op = &ops[i];
        if (op->failed) {
            csilk_json_t* fo = csilk_json_object();
            csilk_json_add_string(fo, "path", op->path ? op->path : "");
            csilk_json_add_string(fo, "error", op->error[0] ? op->error : "patch failed");
            csilk_json_array_append(failed_arr, fo);
            failed_count++;
            continue;
        }
        const char* dest = op->has_move ? op->move_resolved : op->resolved;
        const char* disp = make_relative_display(ctx->workspace_root, dest);
        if (!dry_run) {
            if (op->kind == CODEX_OP_DELETE) {
                if (unlink(op->resolved) != 0) {
                    snprintf(err_buf, sizeof(err_buf), "failed to delete file: %.200s", op->path);
                    if (best_effort) {
                        csilk_json_t* fo = csilk_json_object();
                        csilk_json_add_string(fo, "path", disp);
                        csilk_json_add_string(fo, "error", err_buf);
                        csilk_json_array_append(failed_arr, fo);
                        failed_count++;
                        continue;
                    }
                    csilk_json_free(files_arr);
                    csilk_json_free(applied_arr);
                    csilk_json_free(failed_arr);
                    free(all_diff.data);
                    codex_ops_free(ops, op_count);
                    return ai_tool_json_error(err_buf, 0);
                }
            } else {
                if (ensure_parent_dirs(dest) != 0 ||
                    write_file_atomic(dest,
                                      op->write_content ? op->write_content : op->new_content,
                                      op->write_content ? op->write_len : op->new_len) != 0) {
                    snprintf(err_buf, sizeof(err_buf), "failed to write file: %.200s", disp);
                    if (best_effort) {
                        csilk_json_t* fo = csilk_json_object();
                        csilk_json_add_string(fo, "path", disp);
                        csilk_json_add_string(fo, "error", err_buf);
                        csilk_json_array_append(failed_arr, fo);
                        failed_count++;
                        continue;
                    }
                    csilk_json_free(files_arr);
                    csilk_json_free(applied_arr);
                    csilk_json_free(failed_arr);
                    free(all_diff.data);
                    codex_ops_free(ops, op_count);
                    return ai_tool_json_error(err_buf, 0);
                }
                coding_edit_history_record(dest, op->new_content, op->new_len);
                if (op->has_move && strcmp(op->resolved, op->move_resolved) != 0) {
                    (void)unlink(op->resolved);
                }
                if (applied_resolved_count < 16 && dest && dest[0]) {
                    snprintf(applied_resolved[applied_resolved_count++], PATH_MAX, "%s", dest);
                }
            }
        }
        csilk_json_array_append(files_arr, csilk_json_string_new(disp));
        csilk_json_array_append(applied_arr, csilk_json_string_new(disp));
        applied_count++;
        if (op->rebased) {
            rebased_count++;
        }
        total_added += op->added;
        total_removed += op->removed;
        if (op->diff && op->diff[0]) {
            if (!dry_run && ctx->on_file_diff) {
                ctx->on_file_diff(ctx->tool_call_id, disp, op->diff, ctx->callback_udata);
            }
            if (all_diff.len < CODING_DIFF_PREVIEW_MAX_BYTES) {
                tb_append(&all_diff, op->diff);
            }
        }
    }

    codex_ops_free(ops, op_count);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", failed_count == 0);
    if (dry_run) {
        csilk_json_add_bool(res, "dry_run", true);
    }
    if (best_effort) {
        csilk_json_add_bool(res, "best_effort", true);
    }
    if (rebased_count > 0) {
        csilk_json_add_number(res, "rebased_files", (double)rebased_count);
    }
    csilk_json_add_array(res, "files", files_arr);
    csilk_json_add_array(res, "applied_files", applied_arr);
    if (best_effort || failed_count > 0) {
        csilk_json_add_array(res, "failed_files", failed_arr);
    } else {
        csilk_json_free(failed_arr);
    }
    csilk_json_add_number(res, "lines_added", (double)total_added);
    csilk_json_add_number(res, "lines_removed", (double)total_removed);
    csilk_json_add_string(res, "diff", all_diff.data ? all_diff.data : "");
    free(all_diff.data);
    if (!dry_run && verify_cmd && verify_cmd[0] && applied_count > 0 &&
        !(ctx->cancel_token && *ctx->cancel_token)) {
        coding_run_apply_patch_verify(ctx, verify_cmd, verify_timeout_ms, res);
    }
    if (!dry_run && applied_resolved_count > 0 &&
        !(ctx->cancel_token && *ctx->cancel_token)) {
        csilk_json_t* lsp_diags = csilk_json_array();
        for (size_t k = 0; k < applied_resolved_count && csilk_json_array_size(lsp_diags) < 20; k++) {
            csilk_json_t* darr = coding_lsp_notify_file_saved(
                ctx->workspace_root, applied_resolved[k], true, 250, ctx->cancel_token);
            if (!darr) continue;
            size_t dn = csilk_json_array_size(darr);
            for (size_t j = 0; j < dn && csilk_json_array_size(lsp_diags) < 20; j++) {
                csilk_json_array_append(lsp_diags, csilk_json_copy(csilk_json_array_get(darr, j)));
            }
            csilk_json_free(darr);
        }
        if (csilk_json_array_size(lsp_diags) > 0) {
            csilk_json_add_array(res, "lsp_diagnostics", lsp_diags);
        } else {
            csilk_json_free(lsp_diags);
        }
    }
    return ai_tool_json_serialize_free(res);
}
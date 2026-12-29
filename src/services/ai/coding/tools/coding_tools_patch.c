#include "services/ai/coding/context/coding_edit_history.h"
#include "services/ai/coding/context/coding_file_encoding.h"
#include "services/ai/coding/tools/coding_tools_diff_priv.h"
#include "services/ai/coding/lsp/coding_lsp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/tools/tool_feedback.h"
#include "services/ai/tools/tool_helpers.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

static void
codex_ops_free(codex_file_op_t* ops, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        free(ops[i].path);
        free(ops[i].move_to);
        coding_diff_lv_free(&ops[i].body);
        free(ops[i].orig_content);
        free(ops[i].new_content);
        free(ops[i].write_content);
        free(ops[i].diff);
    }
    free(ops);
}

static bool
codex_op_fail(codex_file_op_t* op, const char* msg)
{
    op->failed = true;
    snprintf(op->error, sizeof(op->error), "%s", (msg && msg[0]) ? msg : "patch failed");
    return true;
}

static bool
codex_op_encode_write(codex_file_op_t* op, char* err, size_t err_cap)
{
    return coding_file_encoding_encode(op->encoding,
                                       op->new_content,
                                       op->new_len,
                                       &op->write_content,
                                       &op->write_len,
                                       err,
                                       err_cap);
}

char*
coding_apply_codex_patch(const ai_tool_context_t* ctx,
                  const char*              patch,
                  bool                     dry_run,
                  bool                     best_effort,
                  const char*              verify_cmd,
                  int                      verify_timeout_ms)
{
    bool       allow_git_write = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    coding_diff_line_vec_t pl = coding_diff_split_lines(patch, NULL);
    size_t     pi = 0;

    while (pi < pl.count && strcmp(pl.lines[pi], "*** Begin Patch") != 0) {
        pi++;
    }
    if (pi >= pl.count) {
        coding_diff_lv_free(&pl);
        return ai_tool_json_error("missing *** Begin Patch marker", 0);
    }
    pi++;

    codex_file_op_t* ops = NULL;
    size_t           op_count = 0;
    size_t           op_cap = 0;
    bool             saw_end = false;
    char             err_buf[512] = {0};

    while (pi < pl.count) {
        const char* line = pl.lines[pi];
        if (strcmp(line, "*** End Patch") == 0) {
            saw_end = true;
            break;
        }
        codex_op_kind_t kind = 0;
        const char*     fpath = NULL;
        if (strncmp(line, "*** Add File: ", 14) == 0) {
            kind = CODEX_OP_ADD;
            fpath = line + 14;
        } else if (strncmp(line, "*** Delete File: ", 17) == 0) {
            kind = CODEX_OP_DELETE;
            fpath = line + 17;
        } else if (strncmp(line, "*** Update File: ", 17) == 0) {
            kind = CODEX_OP_UPDATE;
            fpath = line + 17;
        } else {
            pi++;
            continue;
        }
        if (!fpath || !fpath[0]) {
            snprintf(err_buf, sizeof(err_buf), "empty path in patch directive: %.120s", line);
            coding_diff_lv_free(&pl);
            codex_ops_free(ops, op_count);
            return ai_tool_json_error(err_buf, 0);
        }
        if (op_count == op_cap) {
            size_t           ncap = op_cap == 0 ? 4 : op_cap * 2;
            codex_file_op_t* nops = (codex_file_op_t*)realloc(ops, ncap * sizeof(*ops));
            if (!nops) {
                coding_diff_lv_free(&pl);
                codex_ops_free(ops, op_count);
                return ai_tool_json_error("out of memory parsing patch", 0);
            }
            ops = nops;
            op_cap = ncap;
        }
        codex_file_op_t* op = &ops[op_count++];
        memset(op, 0, sizeof(*op));
        op->kind = kind;
        op->path = strdup(fpath);
        pi++;

        if (kind == CODEX_OP_UPDATE && pi < pl.count &&
            strncmp(pl.lines[pi], "*** Move to: ", 13) == 0) {
            const char* dst = pl.lines[pi] + 13;
            if (dst[0]) {
                op->move_to = strdup(dst);
                op->has_move = true;
            }
            pi++;
        }
        while (pi < pl.count) {
            const char* bl = pl.lines[pi];
            if (strncmp(bl, "*** Add File: ", 14) == 0 ||
                strncmp(bl, "*** Delete File: ", 17) == 0 ||
                strncmp(bl, "*** Update File: ", 17) == 0 ||
                strcmp(bl, "*** End Patch") == 0) {
                break;
            }
            if (kind == CODEX_OP_ADD || kind == CODEX_OP_UPDATE) {
                coding_diff_lv_push(&op->body, bl, strlen(bl));
            }
            pi++;
        }
    }
    coding_diff_lv_free(&pl);

    if (!saw_end) {
        codex_ops_free(ops, op_count);
        return ai_tool_json_error("missing *** End Patch marker", 0);
    }
    if (op_count == 0) {
        codex_ops_free(ops, op_count);
        return ai_tool_json_error("patch contains no file operations", 0);
    }

    /* Phase A: validate paths and compute new contents in memory before touching disk */
    for (size_t i = 0; i < op_count; i++) {
        codex_file_op_t* op = &ops[i];
        err_buf[0] = '\0';
        if (coding_resolve_path_ex(ctx->workspace_root,
                                   (const char* const*)ctx->extra_writable_dirs,
                                   ctx->extra_writable_dir_count,
                                   op->path,
                                   true,
                                   false,
                                   allow_git_write,
                                   op->resolved,
                                   sizeof(op->resolved),
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
            if (best_effort && codex_op_fail(op, err_buf[0] ? err_buf : "invalid write path")) {
                continue;
            }
            codex_ops_free(ops, op_count);
            return ai_tool_json_error(err_buf[0] ? err_buf : "invalid write path", 0);
        }
        if (op->has_move) {
            if (coding_resolve_path_ex(ctx->workspace_root,
                                       (const char* const*)ctx->extra_writable_dirs,
                                       ctx->extra_writable_dir_count,
                                       op->move_to,
                                       true,
                                       false,
                                       allow_git_write,
                                       op->move_resolved,
                                       sizeof(op->move_resolved),
                                       err_buf,
                                       sizeof(err_buf)) != 0) {
                if (best_effort && codex_op_fail(op, err_buf[0] ? err_buf : "invalid move target path")) {
                    continue;
                }
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(err_buf[0] ? err_buf : "invalid move target path", 0);
            }
        }

        const char* disp = make_relative_display(
            ctx->workspace_root, op->has_move ? op->move_resolved : op->resolved);

        if (op->kind == CODEX_OP_ADD) {
            coding_diff_line_vec_t added_lines = {0};
            for (size_t bi = 0; bi < op->body.count; bi++) {
                const char* bl = op->body.lines[bi];
                if (bl[0] == '+') {
                    coding_diff_lv_push(&added_lines, bl + 1, strlen(bl + 1));
                } else {
                    coding_diff_lv_push(&added_lines, bl, strlen(bl));
                }
            }
            op->encoding = CODING_FILE_ENCODING_UTF8;
            if (access(op->resolved, F_OK) == 0) {
                char dec_err[256] = {0};
                if (coding_file_encoding_load_file(op->resolved, 8 * 1024 * 1024, &op->encoding,
                                                   &op->orig_content, NULL, dec_err,
                                                   sizeof(dec_err)) != CODING_FILE_ENCODING_LOAD_OK) {
                    op->failed = true;
                    snprintf(op->error, sizeof(op->error),
                             "binary file cannot be patched as text (%.100s): %.120s",
                             dec_err, op->path);
                    coding_diff_lv_free(&added_lines);
                    continue;
                }
            } else {
                op->orig_content = strdup("");
            }
            op->new_content = coding_diff_join_lines(&added_lines, added_lines.count > 0, &op->new_len);
            coding_diff_lv_free(&added_lines);
            if (!codex_op_encode_write(op, err_buf, sizeof(err_buf))) {
                op->failed = true;
                snprintf(op->error, sizeof(op->error), "%s", err_buf[0] ? err_buf : "encoding failed");
                continue;
            }
            op->diff = coding_diff_generate_simple(
                disp, op->orig_content, op->new_content, &op->added, &op->removed);
        } else if (op->kind == CODEX_OP_DELETE) {
            if (access(op->resolved, F_OK) != 0) {
                char* fmsg = ai_tool_feedback_path_not_found(
                    ctx->workspace_root, op->path, "delete target does not exist");
                snprintf(err_buf, sizeof(err_buf), "%s", fmsg ? fmsg : "delete target does not exist");
                free(fmsg);
                if (best_effort && codex_op_fail(op, err_buf)) {
                    continue;
                }
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(err_buf, 0);
            }
            size_t del_raw_len = 0;
            char*  del_raw = read_entire_file(op->resolved, 8 * 1024 * 1024, &del_raw_len);
            if (!del_raw) {
                snprintf(err_buf, sizeof(err_buf), "failed to read delete target: %.200s", op->path);
                if (best_effort && codex_op_fail(op, err_buf)) {
                    continue;
                }
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(err_buf, 0);
            }
            char del_dec_err[128] = {0};
            if (!coding_file_encoding_decode(del_raw,
                                             del_raw_len,
                                             &op->encoding,
                                             &op->orig_content,
                                             NULL,
                                             del_dec_err,
                                             sizeof(del_dec_err))) {
                op->orig_content = del_raw;
            } else {
                free(del_raw);
            }
            op->new_content = strdup("");
            op->new_len = 0;
            op->diff = coding_diff_generate_simple(disp, op->orig_content, "", &op->added, &op->removed);
        } else if (op->kind == CODEX_OP_UPDATE) {
            if (access(op->resolved, F_OK) != 0) {
                char* fmsg = ai_tool_feedback_path_not_found(
                    ctx->workspace_root, op->path, "update target does not exist");
                snprintf(err_buf, sizeof(err_buf), "%s", fmsg ? fmsg : "update target does not exist");
                free(fmsg);
                if (best_effort && codex_op_fail(op, err_buf)) {
                    continue;
                }
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(err_buf, 0);
            }
            char dec_err[256] = {0};
            size_t orig_len = 0;
            if (coding_file_encoding_load_file(op->resolved, 8 * 1024 * 1024, &op->encoding,
                                               &op->orig_content, &orig_len, dec_err,
                                               sizeof(dec_err)) != CODING_FILE_ENCODING_LOAD_OK) {
                snprintf(err_buf, sizeof(err_buf),
                         "binary file cannot be patched as text (%.100s): %.120s",
                         dec_err, op->path);
                if (best_effort && codex_op_fail(op, err_buf)) {
                    continue;
                }
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(err_buf, 0);
            }
            char* body_text = coding_diff_join_lines(&op->body, op->body.count > 0, NULL);
            bool  applied = coding_edit_history_apply_patch(
                op->resolved, op->orig_content, orig_len, body_text, &op->new_content, &op->new_len,
                &op->rebased, err_buf, sizeof(err_buf));
            free(body_text);
            if (!applied) {
                if (best_effort && codex_op_fail(op, err_buf[0] ? err_buf : "patch failed")) {
                    continue;
                }
                char msg[600];
                snprintf(msg,
                         sizeof(msg),
                         "%.180s: %.360s",
                         op->path,
                         err_buf[0] ? err_buf : "patch failed");
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(msg, 0);
            }
            if (!codex_op_encode_write(op, err_buf, sizeof(err_buf))) {
                if (best_effort && codex_op_fail(op, err_buf[0] ? err_buf : "encoding failed")) {
                    continue;
                }
                char msg[600];
                snprintf(msg, sizeof(msg), "%.180s: %.360s", op->path, err_buf[0] ? err_buf : "encoding failed");
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(msg, 0);
            }
            op->diff = coding_diff_generate_simple(
                disp, op->orig_content, op->new_content, &op->added, &op->removed);
        }
    }

    /* Phase B: commit validated operations (or report preview if dry_run) */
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

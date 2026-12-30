#include "services/ai/coding/context/coding_edit_history.h"
#include "services/ai/coding/context/coding_file_encoding.h"
#include "services/ai/coding/tools/coding_tools_diff_priv.h"
#include "services/ai/coding/tools/coding_tools_patch_types.h"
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

void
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

bool
codex_op_fail(codex_file_op_t* op, const char* msg)
{
    op->failed = true;
    snprintf(op->error, sizeof(op->error), "%s", (msg && msg[0]) ? msg : "patch failed");
    return true;
}

bool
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

    return codex_patch_commit(
        ctx, ops, op_count, dry_run, best_effort, verify_cmd, verify_timeout_ms);
}

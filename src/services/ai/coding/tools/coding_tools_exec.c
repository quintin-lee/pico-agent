#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_outline.h"
#include "services/ai/coding/context/coding_edit_history.h"
#include "services/ai/coding/context/coding_file_encoding.h"
#include "services/ai/coding/lsp/coding_lsp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/schema.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

char*
coding_tool_exec_apply_patch(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    if (ctx->sandbox_mode == AI_SANDBOX_READ_ONLY) {
        return ai_tool_json_error("sandbox_mode is read-only; apply_patch is blocked", 0);
    }
    bool        dry_run = csilk_json_as_bool(csilk_json_get(args, "dry_run"), false);
    bool        best_effort = csilk_json_as_bool(csilk_json_get(args, "best_effort"), false);
    const char* verify_cmd = csilk_json_get_string(args, "verify");
    int         verify_timeout_ms = (int)db_get_int(args, "verify_timeout_ms");
    const char* patch = csilk_json_get_string(args, "patch");
    if (patch && strstr(patch, "*** Begin Patch") != NULL) {
        return coding_apply_codex_patch(ctx, patch, dry_run, best_effort, verify_cmd, verify_timeout_ms);
    }

    const char* rel_path = csilk_json_get_string(args, "path");
    if (!rel_path || !rel_path[0]) {
        return ai_tool_json_error("path is required (unless using *** Begin Patch format)", 0);
    }

    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_git_write = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               rel_path,
                               true,
                               false,
                               allow_git_write,
                               resolved,
                               sizeof(resolved),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid write path", 0);
    }

    bool do_delete = csilk_json_as_bool(csilk_json_get(args, "delete"), false);
    if (do_delete) {
        struct stat st;
        if (stat(resolved, &st) != 0 || !S_ISREG(st.st_mode)) {
            return ai_tool_json_error("delete target does not exist or is not a regular file", 0);
        }
        size_t del_raw_len = 0;
        char*  del_raw = read_entire_file(resolved, 8 * 1024 * 1024, &del_raw_len);
        if (!del_raw) {
            del_raw = strdup("");
            del_raw_len = 0;
        }
        if (!dry_run && unlink(resolved) != 0) {
            free(del_raw);
            return ai_tool_json_error("failed to delete file", 0);
        }
        const char* disp = make_relative_display(ctx->workspace_root, resolved);
        int         added = 0;
        int         removed = 0;
        char*       orig_content = NULL;
        coding_file_encoding_t del_enc = CODING_FILE_ENCODING_UTF8;
        char        del_err[128] = {0};
        if (!coding_file_encoding_decode(del_raw,
                                         del_raw_len,
                                         &del_enc,
                                         &orig_content,
                                         NULL,
                                         del_err,
                                         sizeof(del_err))) {
            orig_content = del_raw;
        } else {
            free(del_raw);
        }
        char* diff = coding_diff_generate_simple(disp, orig_content, "", &added, &removed);
        free(orig_content);
        if (!dry_run && ctx->on_file_diff && diff && diff[0]) {
            ctx->on_file_diff(ctx->tool_call_id, disp, diff, ctx->callback_udata);
        }
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        if (dry_run) {
            csilk_json_add_bool(res, "dry_run", true);
        }
        csilk_json_add_string(res, "path", disp);
        csilk_json_add_bool(res, "deleted", true);
        csilk_json_add_number(res, "lines_added", (double)added);
        csilk_json_add_number(res, "lines_removed", (double)removed);
        csilk_json_add_string(res, "diff", diff ? diff : "");
        free(diff);
        if (!dry_run && verify_cmd && verify_cmd[0] &&
            !(ctx->cancel_token && *ctx->cancel_token)) {
            coding_run_apply_patch_verify(ctx, verify_cmd, verify_timeout_ms, res);
        }
        return ai_tool_json_serialize_free(res);
    }

    const char* old_text = csilk_json_get_string(args, "old_text");
    const char* new_text = csilk_json_get_string(args, "new_text");
    bool        create_if_missing = (csilk_json_get_bool(args, "create_if_missing") != 0);
    bool        replace_all = (csilk_json_get_bool(args, "replace_all") != 0);

    bool   existed = (access(resolved, F_OK) == 0);
    size_t old_len = 0;
    coding_file_encoding_t orig_enc = CODING_FILE_ENCODING_UTF8;
    char*  orig_content = NULL;
    if (existed) {
        size_t raw_len = 0;
        char*  raw = read_entire_file(resolved, 8 * 1024 * 1024, &raw_len);
        if (!raw) {
            return ai_tool_json_error("failed to read target file (missing or too large)", 0);
        }
        char dec_err[256] = {0};
        if (!coding_file_encoding_decode(
                raw, raw_len, &orig_enc, &orig_content, &old_len, dec_err, sizeof(dec_err))) {
            free(raw);
            char msg[384];
            snprintf(msg,
                     sizeof(msg),
                     "binary file cannot be patched as text (%.120s)",
                     dec_err[0] ? dec_err : "unsupported encoding");
            return ai_tool_json_error(msg, 0);
        }
        free(raw);
    } else {
        orig_content = strdup("");
        old_len = 0;
    }
    if (!orig_content) {
        return ai_tool_json_error("failed to read target file (missing or too large)", 0);
    }

    char*  updated = NULL;
    size_t updated_len = 0;
    if (patch && patch[0]) {
        if (!existed) {
            free(orig_content);
            return ai_tool_json_error("target file does not exist for unified diff patch", 0);
        }
        bool patched_rebased = false;
        if (!coding_edit_history_apply_patch(resolved, orig_content, old_len, patch, &updated,
                                             &updated_len, &patched_rebased, err_buf,
                                             sizeof(err_buf))) {
            free(orig_content);
            return ai_tool_json_error(err_buf[0] ? err_buf : "patch failed", 0);
        }
    } else if (old_text && old_text[0]) {
        if (!existed) {
            free(orig_content);
            return ai_tool_json_error("target file does not exist", 0);
        }
        updated = coding_diff_replace_substring_internal(
            orig_content, old_text, new_text ? new_text : "", replace_all, err_buf, sizeof(err_buf));
        if (!updated) {
            free(orig_content);
            return ai_tool_json_error(err_buf[0] ? err_buf : "replacement failed", 0);
        }
        updated_len = strlen(updated);
    } else if (new_text != NULL && (create_if_missing || !existed || old_len == 0)) {
        updated = strdup(new_text);
        updated_len = updated ? strlen(updated) : 0;
    } else {
        free(orig_content);
        return ai_tool_json_error(
            "provide (old_text + new_text), patch (unified diff or *** Begin Patch), delete=true, or (new_text + create_if_missing=true)",
            0);
    }

    if (!updated) {
        free(orig_content);
        return ai_tool_json_error("out of memory applying patch", 0);
    }

    char*  write_bytes = NULL;
    size_t write_len = 0;
    if (!coding_file_encoding_encode(orig_enc,
                                     updated,
                                     updated_len,
                                     &write_bytes,
                                     &write_len,
                                     err_buf,
                                     sizeof(err_buf))) {
        free(orig_content);
        free(updated);
        return ai_tool_json_error(err_buf[0] ? err_buf : "cannot encode patched file", 0);
    }

    if (!dry_run) {
        if (ensure_parent_dirs(resolved) != 0 ||
            write_file_atomic(resolved, write_bytes, write_len) != 0) {
            free(orig_content);
            free(updated);
            free(write_bytes);
            return ai_tool_json_error("failed to write file atomically", 0);
        }
        coding_edit_history_record(resolved, updated, updated_len);
    }

    const char* disp = make_relative_display(ctx->workspace_root, resolved);
    int         added = 0;
    int         removed = 0;
    char*       diff = coding_diff_generate_simple(disp, orig_content, updated, &added, &removed);
    free(orig_content);
    free(updated);
    free(write_bytes);

    if (!dry_run && ctx->on_file_diff && diff && diff[0]) {
        ctx->on_file_diff(ctx->tool_call_id, disp, diff, ctx->callback_udata);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    if (dry_run) {
        csilk_json_add_bool(res, "dry_run", true);
    }
    csilk_json_add_string(res, "path", disp);
    csilk_json_add_bool(res, "created", !existed);
    csilk_json_add_number(res, "lines_added", (double)added);
    csilk_json_add_number(res, "lines_removed", (double)removed);
    csilk_json_add_string(res, "diff", diff ? diff : "");
    free(diff);
    if (!dry_run && verify_cmd && verify_cmd[0] &&
        !(ctx->cancel_token && *ctx->cancel_token)) {
        coding_run_apply_patch_verify(ctx, verify_cmd, verify_timeout_ms, res);
    }
    if (!dry_run && !(ctx->cancel_token && *ctx->cancel_token)) {
        csilk_json_t* lsp_diags = coding_lsp_notify_file_saved(
            ctx->workspace_root, resolved, true, 250, ctx->cancel_token);
        if (lsp_diags && csilk_json_array_size(lsp_diags) > 0) {
            csilk_json_add_array(res, "lsp_diagnostics", lsp_diags);
        } else if (lsp_diags) {
            csilk_json_free(lsp_diags);
        }
    }
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 5: shell_exec                                                         */
/* -------------------------------------------------------------------------- */


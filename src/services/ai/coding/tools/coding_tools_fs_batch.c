/**
 * @file coding_tools_fs_batch.c
 * @brief Batch multi-file reading support for the `read_file` coding tool.
 */
#include "services/ai/coding/tools/coding_tools_fs_priv.h"
#include "services/ai/coding/context/coding_file_encoding.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/tools/tool_feedback.h"
#include "services/ai/tools/tool_helpers.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define READ_FILE_BATCH_MAX_FILES     12
#define READ_FILE_BATCH_DEFAULT_LINES 200
#define READ_FILE_BATCH_MAX_BYTES     20480

static void
read_batch_entry(const ai_tool_context_t* ctx,
                 const char*              rel_path,
                 int64_t                  start_line,
                 int64_t                  max_lines,
                 size_t                   remaining_bytes,
                 bool*                    io_batch_truncated,
                 size_t*                  io_bytes_used,
                 csilk_json_t*            out_files)
{
    csilk_json_t* entry = csilk_json_object();
    char          resolved[PATH_MAX];
    char          err_buf[256] = {0};
    bool          allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);

    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               rel_path,
                               false,
                               allow_outside,
                               false,
                               resolved,
                               sizeof(resolved),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        csilk_json_add_string(entry, "path", rel_path);
        csilk_json_add_string(entry, "error", err_buf[0] ? err_buf : "invalid path");
        csilk_json_array_append(out_files, entry);
        return;
    }

    const char* disp_path = make_relative_display(ctx->workspace_root, resolved);
    struct stat st;
    if (stat(resolved, &st) != 0 || !S_ISREG(st.st_mode)) {
        char* fmsg = ai_tool_feedback_path_not_found(
            ctx->workspace_root, rel_path, "file does not exist or is not a regular file");
        csilk_json_add_string(entry, "path", disp_path);
        csilk_json_add_string(
            entry, "error", fmsg ? fmsg : "file does not exist or is not a regular file");
        free(fmsg);
        csilk_json_array_append(out_files, entry);
        return;
    }
    if (st.st_size > 16 * 1024 * 1024) {
        csilk_json_add_string(entry, "path", disp_path);
        csilk_json_add_string(entry, "error", "file exceeds 16MB limit");
        csilk_json_array_append(out_files, entry);
        return;
    }
    if (remaining_bytes == 0) {
        csilk_json_add_string(entry, "path", disp_path);
        csilk_json_add_bool(entry, "truncated", true);
        csilk_json_add_number(entry, "next_start_line", (double)start_line);
        csilk_json_add_string(entry, "content", "");
        csilk_json_add_string(entry, "note", "batch byte budget reached; read separately");
        csilk_json_array_append(out_files, entry);
        *io_batch_truncated = true;
        return;
    }

    size_t raw_len = 0;
    char*  raw = read_entire_file(resolved, 16 * 1024 * 1024, &raw_len);
    if (!raw) {
        csilk_json_add_string(entry, "path", disp_path);
        csilk_json_add_string(entry, "error", "failed to open file");
        csilk_json_array_append(out_files, entry);
        return;
    }
    coding_file_encoding_t file_enc = CODING_FILE_ENCODING_UTF8;
    char*                  utf8 = NULL;
    size_t                 utf8_len = 0;
    char                   dec_err[256] = {0};
    if (!coding_file_encoding_decode(
            raw, raw_len, &file_enc, &utf8, &utf8_len, dec_err, sizeof(dec_err))) {
        free(raw);
        csilk_json_add_string(entry, "path", disp_path);
        csilk_json_add_string(
            entry,
            "error",
            dec_err[0] ? dec_err
                       : "file appears to be binary; use shell_exec or view_image instead");
        csilk_json_array_append(out_files, entry);
        return;
    }
    free(raw);
    const char* encoding = coding_file_encoding_name(file_enc);
    FILE*       fp = fmemopen(utf8, utf8_len, "rb");
    if (!fp) {
        free(utf8);
        csilk_json_add_string(entry, "path", disp_path);
        csilk_json_add_string(entry, "error", "failed to open file");
        csilk_json_array_append(out_files, entry);
        return;
    }

    tbuf_t  out = {0};
    char*   line = NULL;
    size_t  cap = 0;
    ssize_t len = 0;
    int64_t line_no = 0;
    int64_t first_out = 0;
    int64_t last_out = 0;
    bool    truncated = false;
    int64_t eff_end = start_line + max_lines - 1;

    while ((len = getline(&line, &cap, fp)) >= 0) {
        line_no++;
        if (line_no < start_line) {
            continue;
        }
        if (line_no > eff_end || out.len >= remaining_bytes) {
            truncated = true;
            continue;
        }
        char prefix[32];
        snprintf(prefix, sizeof(prefix), "%lld: ", (long long)line_no);
        tb_append(&out, prefix);
        if ((size_t)len > READ_FILE_MAX_LINE_BYTES) {
            size_t cut = READ_FILE_MAX_LINE_BYTES;
            while (cut > 0 && ((unsigned char)line[cut] & 0xC0) == 0x80) {
                cut--;
            }
            tb_append_n(&out, line, cut);
            char note[64];
            snprintf(note, sizeof(note), " ... [line truncated, %zd bytes total]\n", len);
            tb_append(&out, note);
            truncated = true;
        } else {
            tb_append_n(&out, line, (size_t)len);
            if (len == 0 || line[len - 1] != '\n') {
                tb_append_n(&out, "\n", 1);
            }
        }
        if (first_out == 0) {
            first_out = line_no;
        }
        last_out = line_no;
    }
    free(line);
    fclose(fp);
    free(utf8);

    *io_bytes_used += out.len;
    if (truncated) {
        *io_batch_truncated = true;
    }

    csilk_json_add_string(entry, "path", disp_path);
    csilk_json_add_string(entry, "encoding", encoding ? encoding : "utf-8");
    csilk_json_add_number(entry, "start_line", (double)(first_out > 0 ? first_out : start_line));
    csilk_json_add_number(entry, "end_line", (double)last_out);
    csilk_json_add_number(entry, "total_lines", (double)line_no);
    csilk_json_add_bool(entry, "truncated", truncated);
    if (truncated && last_out < line_no) {
        csilk_json_add_number(entry, "next_start_line", (double)(last_out + 1));
    }
    csilk_json_add_string(entry, "content", out.data ? out.data : "");
    free(out.data);
    csilk_json_array_append(out_files, entry);
}

char*
coding_tools_fs_priv_exec_read_file_batch(const ai_tool_context_t* ctx,
                                          const csilk_json_t*      paths_arr,
                                          int64_t                  start_line,
                                          int64_t                  end_line,
                                          int64_t                  limit_arg)
{
    const char* paths[READ_FILE_BATCH_MAX_FILES];
    size_t      total_in = csilk_json_array_size(paths_arr);
    size_t      path_count = 0;
    bool        batch_truncated = false;

    for (size_t i = 0; i < total_in; i++) {
        if (path_count >= READ_FILE_BATCH_MAX_FILES) {
            batch_truncated = true;
            break;
        }
        const csilk_json_t* it = csilk_json_array_get(paths_arr, i);
        const char*         p = it ? csilk_json_string_value(it) : NULL;
        if (p && p[0]) {
            paths[path_count++] = p;
        }
    }
    if (path_count == 0) {
        return ai_tool_json_error("paths must contain 1..12 non-empty file paths", 0);
    }

    int64_t eff_start = (start_line >= 1) ? start_line : 1;
    int64_t max_lines = (end_line >= eff_start)
                            ? (end_line - eff_start + 1)
                            : ((limit_arg > 0) ? limit_arg : READ_FILE_BATCH_DEFAULT_LINES);
    if (max_lines > 2000) {
        max_lines = 2000;
    }

    csilk_json_t* files_arr = csilk_json_array();
    size_t        bytes_used = 0;
    for (size_t i = 0; i < path_count; i++) {
        if (ctx->cancel_token && *ctx->cancel_token) {
            batch_truncated = true;
            break;
        }
        size_t rem = (bytes_used < READ_FILE_BATCH_MAX_BYTES)
                         ? (READ_FILE_BATCH_MAX_BYTES - bytes_used)
                         : 0;
        read_batch_entry(
            ctx, paths[i], eff_start, max_lines, rem, &batch_truncated, &bytes_used, files_arr);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "mode", "batch");
    csilk_json_add_number(res, "file_count", (double)csilk_json_array_size(files_arr));
    csilk_json_add_bool(res, "truncated", batch_truncated);
    csilk_json_add_array(res, "files", files_arr);
    return ai_tool_json_serialize_free(res);
}

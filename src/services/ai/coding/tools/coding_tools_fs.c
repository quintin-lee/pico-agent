#include "services/ai/coding/tools/coding_tools_fs_priv.h"
#include "services/ai/coding/context/coding_file_encoding.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/tools/tool_feedback.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

typedef struct {
    int64_t start;
    int64_t end;
} line_range_t;

static char*
exec_read_file_ranges(const char*         workspace_root,
                      const char*         resolved,
                      FILE*               fp,
                      const csilk_json_t* ranges_arr,
                      const char*         encoding)
{
    size_t       rcnt = csilk_json_array_size(ranges_arr);
    line_range_t ranges[16];
    size_t       valid_n = 0;
    for (size_t i = 0; i < rcnt && valid_n < 16; i++) {
        const csilk_json_t* r = csilk_json_array_get(ranges_arr, i);
        if (!r || !csilk_json_is_array(r) || csilk_json_array_size(r) < 2) {
            continue;
        }
        int64_t s = (int64_t)csilk_json_int_value(csilk_json_array_get(r, 0));
        int64_t e = (int64_t)csilk_json_int_value(csilk_json_array_get(r, 1));
        if (s < 1) {
            s = 1;
        }
        if (e < s) {
            continue;
        }
        ranges[valid_n].start = s;
        ranges[valid_n].end = e;
        valid_n++;
    }
    if (valid_n == 0) {
        fclose(fp);
        return ai_tool_json_error("ranges must contain [start_line, end_line] pairs with 1 <= start <= end", 0);
    }

    char**  lines = NULL;
    size_t* lens = NULL;
    size_t  total = 0;
    size_t  cap_arr = 0;
    char*   line = NULL;
    size_t  lcap = 0;
    ssize_t llen = 0;
    while ((llen = getline(&line, &lcap, fp)) >= 0) {
        if (total >= cap_arr) {
            size_t  ncap = (cap_arr == 0) ? 256 : cap_arr * 2;
            char**  nl = (char**)realloc(lines, ncap * sizeof(char*));
            size_t* nlen = (size_t*)realloc(lens, ncap * sizeof(size_t));
            if (!nl || !nlen) {
                if (nl) lines = nl;
                if (nlen) lens = nlen;
                free(line);
                fclose(fp);
                for (size_t i = 0; i < total; i++) free(lines[i]);
                free(lines);
                free(lens);
                return ai_tool_json_error("out of memory reading file", 0);
            }
            lines = nl;
            lens = nlen;
            cap_arr = ncap;
        }
        lines[total] = (char*)malloc((size_t)llen + 1);
        if (!lines[total]) {
            free(line);
            fclose(fp);
            for (size_t i = 0; i < total; i++) free(lines[i]);
            free(lines);
            free(lens);
            return ai_tool_json_error("out of memory reading file", 0);
        }
        memcpy(lines[total], line, (size_t)llen);
        lines[total][llen] = '\0';
        lens[total] = (size_t)llen;
        total++;
    }
    free(line);
    fclose(fp);

    /* Sort ranges by start_line */
    for (size_t i = 0; i + 1 < valid_n; i++) {
        for (size_t j = i + 1; j < valid_n; j++) {
            if (ranges[j].start < ranges[i].start) {
                line_range_t tmp = ranges[i];
                ranges[i] = ranges[j];
                ranges[j] = tmp;
            }
        }
    }

    tbuf_t out = {0};
    int    emitted_lines = 0;
    int    ranges_returned = 0;
    bool   truncated = false;
    int64_t last_ln = 0;
    for (size_t r = 0; r < valid_n; r++) {
        if (ranges[r].start > (int64_t)total) {
            continue;
        }
        if (emitted_lines >= 2000 || out.len >= READ_FILE_MAX_BYTES) {
            truncated = true;
            break;
        }
        int64_t s = ranges[r].start;
        int64_t e = ranges[r].end;
        if (e > (int64_t)total) {
            e = (int64_t)total;
        }
        char hdr[64];
        snprintf(hdr, sizeof(hdr), "--- lines %lld-%lld ---\n", (long long)s, (long long)e);
        tb_append(&out, hdr);
        ranges_returned++;
        for (int64_t ln = s; ln <= e; ln++) {
            if (emitted_lines >= 2000 || out.len >= READ_FILE_MAX_BYTES) {
                truncated = true;
                break;
            }
            size_t idx = (size_t)(ln - 1);
            char   prefix[32];
            snprintf(prefix, sizeof(prefix), "%lld: ", (long long)ln);
            tb_append(&out, prefix);
            if (lens[idx] > READ_FILE_MAX_LINE_BYTES) {
                size_t cut = READ_FILE_MAX_LINE_BYTES;
                while (cut > 0 && ((unsigned char)lines[idx][cut] & 0xC0) == 0x80) {
                    cut--;
                }
                tb_append_n(&out, lines[idx], cut);
                char note[64];
                snprintf(note, sizeof(note), " ... [line truncated, %zu bytes total]\n", lens[idx]);
                tb_append(&out, note);
                truncated = true;
            } else {
                tb_append_n(&out, lines[idx], lens[idx]);
                if (lens[idx] == 0 || lines[idx][lens[idx] - 1] != '\n') {
                    tb_append_n(&out, "\n", 1);
                }
            }
            emitted_lines++;
            last_ln = ln;
        }
    }

    for (size_t i = 0; i < total; i++) {
        free(lines[i]);
    }
    free(lines);
    free(lens);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "path", make_relative_display(workspace_root, resolved));
    csilk_json_add_string(res, "mode", "ranges");
    csilk_json_add_string(res, "encoding", encoding ? encoding : "utf-8");
    csilk_json_add_number(res, "ranges_returned", (double)ranges_returned);
    csilk_json_add_number(res, "total_lines", (double)total);
    csilk_json_add_bool(res, "truncated", truncated);
    /* Resume hint: first line not yet emitted, so the model can continue
     * reading without guessing where the output stopped. */
    if (truncated && last_ln > 0 && last_ln < (int64_t)total) {
        csilk_json_add_number(res, "next_start_line", (double)(last_ln + 1));
    }
    csilk_json_add_string(res, "content", out.data ? out.data : "");
    free(out.data);
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_read_file(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char*         rel_path = csilk_json_get_string(args, "path");
    const csilk_json_t* paths_arr = csilk_json_get_array(args, "paths");
    const char*         mode = csilk_json_get_string(args, "mode");
    int64_t start_line = db_get_int(args, "start_line");
    int64_t end_line = db_get_int(args, "end_line");
    int64_t limit_arg = db_get_int(args, "limit");
    if (start_line < 1) {
        int64_t offset = db_get_int(args, "offset");
        start_line = (offset >= 1) ? offset : 1;
    }
    if (end_line < start_line && limit_arg > 0) {
        end_line = start_line + limit_arg - 1;
    }

    if (paths_arr && csilk_json_is_array(paths_arr) && csilk_json_array_size(paths_arr) > 0) {
        if (csilk_json_array_size(paths_arr) == 1 && (!rel_path || !rel_path[0])) {
            const csilk_json_t* only = csilk_json_array_get(paths_arr, 0);
            const char*         only_p = only ? csilk_json_string_value(only) : NULL;
            const csilk_json_t* r_arr = csilk_json_get_array(args, "ranges");
            if (only_p && only_p[0] &&
                ((r_arr && csilk_json_is_array(r_arr) && csilk_json_array_size(r_arr) > 0) ||
                 (mode && strcasecmp(mode, "indentation") == 0))) {
                rel_path = only_p;
            } else {
                return coding_tools_fs_priv_exec_read_file_batch(
                    ctx, paths_arr, start_line, end_line, limit_arg);
            }
        } else {
            return coding_tools_fs_priv_exec_read_file_batch(
                ctx, paths_arr, start_line, end_line, limit_arg);
        }
    }

    if (!rel_path || !rel_path[0]) {
        return ai_tool_json_error("path or paths is required", 0);
    }

    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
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
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid path", 0);
    }

    struct stat st;
    if (stat(resolved, &st) != 0 || !S_ISREG(st.st_mode)) {
        char* fmsg = ai_tool_feedback_path_not_found(
            ctx->workspace_root, rel_path, "file does not exist or is not a regular file");
        if (fmsg) {
            char* fres = ai_tool_json_error(fmsg, 0);
            free(fmsg);
            return fres;
        }
        return ai_tool_json_error("file does not exist or is not a regular file", 0);
    }
    if (st.st_size > 16 * 1024 * 1024) {
        return ai_tool_json_error("file exceeds 16MB limit", 0);
    }

    size_t raw_len = 0;
    char*  raw = read_entire_file(resolved, 16 * 1024 * 1024, &raw_len);
    if (!raw) {
        return ai_tool_json_error("failed to open file", 0);
    }
    coding_file_encoding_t file_enc = CODING_FILE_ENCODING_UTF8;
    char*                  utf8 = NULL;
    size_t                 utf8_len = 0;
    char                   dec_err[256] = {0};
    if (!coding_file_encoding_decode(
            raw, raw_len, &file_enc, &utf8, &utf8_len, dec_err, sizeof(dec_err))) {
        free(raw);
        return ai_tool_json_error(
            dec_err[0] ? dec_err : "file appears to be binary; use shell_exec or view_image instead",
            0);
    }
    free(raw);
    const char* encoding = coding_file_encoding_name(file_enc);
    FILE*       fp = fmemopen(utf8, utf8_len, "rb");
    if (!fp) {
        free(utf8);
        return ai_tool_json_error("failed to open file", 0);
    }

    const csilk_json_t* ranges_arr = csilk_json_get_array(args, "ranges");
    if (ranges_arr && csilk_json_is_array(ranges_arr) && csilk_json_array_size(ranges_arr) > 0) {
        char* result = exec_read_file_ranges(
            ctx->workspace_root, resolved, fp, ranges_arr, encoding);
        free(utf8);
        return result;
    }

    if (mode && strcasecmp(mode, "indentation") == 0) {
        const csilk_json_t* ind_obj = csilk_json_get_object(args, "indentation");
        char* result = coding_tools_fs_priv_exec_read_file_indentation(
            ctx->workspace_root, resolved, fp, start_line, limit_arg, ind_obj, encoding);
        free(utf8);
        return result;
    }

    tbuf_t  out = {0};
    char*   line = NULL;
    size_t  cap = 0;
    ssize_t len = 0;
    int64_t line_no = 0;
    int64_t first_out = 0;
    int64_t last_out = 0;
    bool    truncated = false;
    int64_t max_lines = (end_line >= start_line) ? (end_line - start_line + 1) : READ_FILE_DEFAULT_MAX_LINES;
    if (max_lines > 2000) {
        max_lines = 2000;
    }
    int64_t eff_end = start_line + max_lines - 1;

    while ((len = getline(&line, &cap, fp)) >= 0) {
        line_no++;
        if (line_no < start_line) {
            continue;
        }
        if (line_no > eff_end) {
            truncated = true;
            continue;
        }
        if (out.len >= READ_FILE_MAX_BYTES) {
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

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "path", make_relative_display(ctx->workspace_root, resolved));
    csilk_json_add_string(res, "encoding", encoding ? encoding : "utf-8");
    csilk_json_add_number(res, "start_line", (double)(first_out > 0 ? first_out : start_line));
    csilk_json_add_number(res, "end_line", (double)last_out);
    csilk_json_add_number(res, "total_lines", (double)line_no);
    csilk_json_add_bool(res, "truncated", truncated);
    if (truncated && last_out < line_no) {
        csilk_json_add_number(res, "next_start_line", (double)(last_out + 1));
    }
    csilk_json_add_string(res, "content", out.data ? out.data : "");
    free(out.data);
    return ai_tool_json_serialize_free(res);
}

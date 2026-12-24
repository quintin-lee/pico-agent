#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_outline.h"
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

#define READ_FILE_DEFAULT_MAX_LINES 400
#define READ_FILE_MAX_BYTES 32768
#define READ_FILE_MAX_LINE_BYTES 2048
#define LIST_DIR_DEFAULT_MAX_ENTRIES 150

static int
calc_line_indent(const char* s)
{
    if (!s) {
        return -1;
    }
    int ind = 0;
    for (const char* p = s; *p; p++) {
        if (*p == ' ') {
            ind++;
        } else if (*p == '\t') {
            ind += 4;
        } else if (*p == '\r' || *p == '\n') {
            return -1;
        } else {
            return ind;
        }
    }
    return -1;
}

static bool
is_header_comment_line(const char* s)
{
    if (!s) {
        return false;
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    return (s[0] == '/' && (s[1] == '/' || s[1] == '*')) ||
           s[0] == '*' || s[0] == '#' || s[0] == '@';
}

static bool
is_closing_block_line(const char* s)
{
    if (!s) {
        return false;
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    if (s[0] == '}' || s[0] == ']' || s[0] == ')') {
        return true;
    }
    static const char* const k_kw[] = {"end", "endif", "endfor", "endwhile"};
    for (size_t i = 0; i < sizeof(k_kw) / sizeof(k_kw[0]); i++) {
        size_t len = strlen(k_kw[i]);
        if (strncmp(s, k_kw[i], len) == 0 &&
            (s[len] == '\0' || isspace((unsigned char)s[len]) || s[len] == ';' || s[len] == '\r' ||
             s[len] == '\n')) {
            return true;
        }
    }
    return false;
}

static char*
exec_read_file_indentation(const char*         workspace_root,
                           const char*         resolved,
                           FILE*               fp,
                           int64_t             start_line_fallback,
                           int64_t             limit_fallback,
                           const csilk_json_t* ind_obj)
{
    char**  lines = NULL;
    size_t* lens = NULL;
    size_t  total = 0;
    size_t  cap_arr = 0;
    char*   line = NULL;
    size_t  lcap = 0;
    ssize_t llen = 0;

    while ((llen = getline(&line, &lcap, fp)) >= 0) {
        if (total >= cap_arr) {
            size_t ncap = (cap_arr == 0) ? 256 : cap_arr * 2;
            char** nl = (char**)realloc(lines, ncap * sizeof(char*));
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

    int64_t anchor = ind_obj ? db_get_int(ind_obj, "anchor_line") : 0;
    if (anchor < 1) {
        anchor = (start_line_fallback >= 1) ? start_line_fallback : 1;
    }
    int64_t max_levels = ind_obj ? db_get_int(ind_obj, "max_levels") : 0;
    const csilk_json_t* isib_node = ind_obj ? csilk_json_get(ind_obj, "include_siblings") : NULL;
    bool include_siblings = isib_node ? csilk_json_as_bool(isib_node, false) : false;
    const csilk_json_t* ihdr_node = ind_obj ? csilk_json_get(ind_obj, "include_header") : NULL;
    bool include_header = ihdr_node ? csilk_json_as_bool(ihdr_node, true) : true;
    int64_t max_lines = ind_obj ? db_get_int(ind_obj, "max_lines") : 0;
    if (max_lines <= 0) {
        max_lines = (limit_fallback > 0) ? limit_fallback : 200;
    }
    if (max_lines > 2000) {
        max_lines = 2000;
    }

    if (total == 0) {
        free(lines);
        free(lens);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_string(res, "path", make_relative_display(workspace_root, resolved));
        csilk_json_add_string(res, "mode", "indentation");
        csilk_json_add_number(res, "anchor_line", 1);
        csilk_json_add_number(res, "start_line", 1);
        csilk_json_add_number(res, "end_line", 0);
        csilk_json_add_number(res, "total_lines", 0);
        csilk_json_add_bool(res, "truncated", false);
        csilk_json_add_string(res, "content", "");
        return ai_tool_json_serialize_free(res);
    }

    if ((size_t)anchor > total) {
        anchor = (int64_t)total;
    }
    size_t a_idx = (size_t)(anchor - 1);

    int anchor_ind = calc_line_indent(lines[a_idx]);
    if (anchor_ind < 0) {
        for (size_t i = a_idx + 1; i < total; i++) {
            int ind = calc_line_indent(lines[i]);
            if (ind >= 0) {
                anchor_ind = ind;
                break;
            }
        }
    }
    if (anchor_ind < 0) {
        for (size_t i = a_idx; i > 0; i--) {
            int ind = calc_line_indent(lines[i - 1]);
            if (ind >= 0) {
                anchor_ind = ind;
                break;
            }
        }
    }
    if (anchor_ind < 0) {
        anchor_ind = 0;
    }

    int target_ind = 0;
    if (max_levels > 0) {
        int     cur_ind = anchor_ind;
        int64_t levels_left = max_levels;
        for (size_t i = a_idx; i > 0 && cur_ind > 0 && levels_left > 0; i--) {
            int ind = calc_line_indent(lines[i - 1]);
            if (ind >= 0 && ind < cur_ind) {
                cur_ind = ind;
                levels_left--;
            }
        }
        target_ind = cur_ind;
    }

    size_t block_start = a_idx;
    if (calc_line_indent(lines[a_idx]) < 0 || calc_line_indent(lines[a_idx]) > target_ind ||
        include_siblings) {
        for (size_t i = a_idx; i > 0; i--) {
            int ind = calc_line_indent(lines[i - 1]);
            if (ind < 0) {
                block_start = i - 1;
                continue;
            }
            if (ind > target_ind || (include_siblings && ind == target_ind)) {
                block_start = i - 1;
                continue;
            }
            if (ind == target_ind) {
                block_start = i - 1;
                break;
            }
            /* ind < target_ind: parent header line; stop before it when max_levels limited */
            block_start = (max_levels > 0) ? block_start : (i - 1);
            break;
        }
    }
    while (block_start < a_idx && calc_line_indent(lines[block_start]) < 0) {
        block_start++;
    }

    if (include_header) {
        int hdr_base_ind = calc_line_indent(lines[block_start]);
        if (hdr_base_ind < 0) {
            hdr_base_ind = target_ind;
        }
        size_t s = block_start;
        while (s > 0) {
            int ind = calc_line_indent(lines[s - 1]);
            if (ind >= 0 && ind <= hdr_base_ind && is_header_comment_line(lines[s - 1])) {
                s--;
            } else {
                break;
            }
        }
        block_start = s;
    }

    size_t block_end = a_idx;
    for (size_t i = a_idx; i + 1 < total; i++) {
        int ni = calc_line_indent(lines[i + 1]);
        if (ni < 0 || ni > target_ind) {
            block_end = i + 1;
            continue;
        }
        if (ni == target_ind) {
            if (include_siblings) {
                block_end = i + 1;
                continue;
            }
            if (is_closing_block_line(lines[i + 1])) {
                block_end = i + 1;
            }
            break;
        }
        break;
    }
    while (block_end > a_idx && calc_line_indent(lines[block_end]) < 0) {
        block_end--;
    }

    bool truncated = false;
    size_t win_start = block_start;
    size_t win_end = block_end;
    if ((int64_t)(win_end - win_start + 1) > max_lines) {
        truncated = true;
        size_t span = (size_t)max_lines;
        if (a_idx - win_start < span) {
            win_end = win_start + span - 1;
        } else {
            size_t half = span / 2;
            win_start = (a_idx > half) ? (a_idx - half) : 0;
            win_end = win_start + span - 1;
            if (win_end >= total) {
                win_end = total - 1;
                win_start = (win_end + 1 > span) ? (win_end + 1 - span) : 0;
            }
        }
    }

    tbuf_t  out = {0};
    int64_t first_out = 0;
    int64_t last_out = 0;
    for (size_t i = win_start; i <= win_end; i++) {
        if (out.len >= READ_FILE_MAX_BYTES) {
            truncated = true;
            break;
        }
        int64_t line_no = (int64_t)(i + 1);
        char    prefix[32];
        snprintf(prefix, sizeof(prefix), "%lld: ", (long long)line_no);
        tb_append(&out, prefix);
        if (lens[i] > READ_FILE_MAX_LINE_BYTES) {
            size_t cut = READ_FILE_MAX_LINE_BYTES;
            while (cut > 0 && ((unsigned char)lines[i][cut] & 0xC0) == 0x80) {
                cut--;
            }
            tb_append_n(&out, lines[i], cut);
            char note[64];
            snprintf(note, sizeof(note), " ... [line truncated, %zu bytes total]\n", lens[i]);
            tb_append(&out, note);
            truncated = true;
        } else {
            tb_append_n(&out, lines[i], lens[i]);
            if (lens[i] == 0 || lines[i][lens[i] - 1] != '\n') {
                tb_append_n(&out, "\n", 1);
            }
        }
        if (first_out == 0) {
            first_out = line_no;
        }
        last_out = line_no;
    }

    for (size_t i = 0; i < total; i++) {
        free(lines[i]);
    }
    free(lines);
    free(lens);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "path", make_relative_display(workspace_root, resolved));
    csilk_json_add_string(res, "mode", "indentation");
    csilk_json_add_number(res, "anchor_line", (double)anchor);
    csilk_json_add_number(res, "start_line", (double)(first_out > 0 ? first_out : anchor));
    csilk_json_add_number(res, "end_line", (double)last_out);
    csilk_json_add_number(res, "total_lines", (double)total);
    csilk_json_add_bool(res, "truncated", truncated);
    csilk_json_add_string(res, "content", out.data ? out.data : "");
    free(out.data);
    return ai_tool_json_serialize_free(res);
}

typedef struct {
    int64_t start;
    int64_t end;
} line_range_t;

static char*
exec_read_file_ranges(const char*         workspace_root,
                      const char*         resolved,
                      FILE*               fp,
                      const csilk_json_t* ranges_arr)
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

    tbuf_t  out = {0};
    int     emitted_lines = 0;
    int     ranges_returned = 0;
    bool    truncated = false;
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
    csilk_json_add_number(res, "ranges_returned", (double)ranges_returned);
    csilk_json_add_number(res, "total_lines", (double)total);
    csilk_json_add_bool(res, "truncated", truncated);
    csilk_json_add_string(res, "content", out.data ? out.data : "");
    free(out.data);
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_read_file(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* rel_path = csilk_json_get_string(args, "path");
    const char* mode = csilk_json_get_string(args, "mode");
    if (!rel_path || !rel_path[0]) {
        return ai_tool_json_error("path is required", 0);
    }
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
        return ai_tool_json_error("file does not exist or is not a regular file", 0);
    }
    if (st.st_size > 16 * 1024 * 1024) {
        return ai_tool_json_error("file exceeds 16MB limit", 0);
    }

    FILE* fp = fopen(resolved, "rb");
    if (!fp) {
        return ai_tool_json_error("failed to open file", 0);
    }

    char   peek[8192];
    size_t pn = fread(peek, 1, sizeof(peek), fp);
    if (buffer_looks_binary(peek, pn)) {
        fclose(fp);
        return ai_tool_json_error("file appears to be binary; use shell_exec or view_image instead", 0);
    }
    if (fseeko(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return ai_tool_json_error("failed to rewind file", 0);
    }

    const csilk_json_t* ranges_arr = csilk_json_get_array(args, "ranges");
    if (ranges_arr && csilk_json_is_array(ranges_arr) && csilk_json_array_size(ranges_arr) > 0) {
        return exec_read_file_ranges(ctx->workspace_root, resolved, fp, ranges_arr);
    }

    if (mode && strcasecmp(mode, "indentation") == 0) {
        const csilk_json_t* ind_obj = csilk_json_get_object(args, "indentation");
        return exec_read_file_indentation(
            ctx->workspace_root, resolved, fp, start_line, limit_arg, ind_obj);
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

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "path", make_relative_display(ctx->workspace_root, resolved));
    csilk_json_add_number(res, "start_line", (double)(first_out > 0 ? first_out : start_line));
    csilk_json_add_number(res, "end_line", (double)last_out);
    csilk_json_add_number(res, "total_lines", (double)line_no);
    csilk_json_add_bool(res, "truncated", truncated);
    csilk_json_add_string(res, "content", out.data ? out.data : "");
    free(out.data);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 2: list_dir                                                           */
/* -------------------------------------------------------------------------- */

static void
list_dir_walk_paged(const char*   root_real,
                    const char*   dir_path,
                    int           depth,
                    int           max_depth,
                    int           offset,
                    int           limit,
                    int           walk_cap,
                    int*          seen,
                    int*          emitted,
                    bool*         truncated,
                    csilk_json_t* entries)
{
    if (depth > max_depth || *seen >= walk_cap) {
        if (depth <= max_depth && *seen >= walk_cap) {
            *truncated = true;
        }
        return;
    }
    struct dirent** namelist = NULL;
    int             n = scandir(dir_path, &namelist, NULL, alphasort);
    if (n < 0) {
        return;
    }
    for (int i = 0; i < n; i++) {
        struct dirent* ent = namelist[i];
        if (!should_skip_dir(ent->d_name)) {
            if (*seen >= walk_cap) {
                *truncated = true;
            } else {
                char full[PATH_MAX];
                if (snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name) < (int)sizeof(full)) {
                    struct stat st;
                    if (lstat(full, &st) == 0) {
                        (*seen)++;
                        if (*seen >= offset && *emitted < limit) {
                            csilk_json_t* obj = csilk_json_object();
                            csilk_json_add_string(obj, "path", make_relative_display(root_real, full));
                            if (S_ISDIR(st.st_mode)) {
                                csilk_json_add_string(obj, "type", "dir");
                                csilk_json_add_number(obj, "size", 0);
                            } else {
                                csilk_json_add_string(obj, "type", S_ISLNK(st.st_mode) ? "symlink" : "file");
                                csilk_json_add_number(obj, "size", (double)st.st_size);
                            }
                            csilk_json_array_append(entries, obj);
                            (*emitted)++;
                        }
                        if (S_ISDIR(st.st_mode) && depth < max_depth) {
                            list_dir_walk_paged(root_real,
                                                full,
                                                depth + 1,
                                                max_depth,
                                                offset,
                                                limit,
                                                walk_cap,
                                                seen,
                                                emitted,
                                                truncated,
                                                entries);
                        }
                    }
                }
            }
        }
        free(ent);
    }
    free(namelist);
}

char*
coding_tool_exec_list_dir(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* rel_path = csilk_json_get_string(args, "path");
    int         max_depth = (int)db_get_int(args, "max_depth");
    if (max_depth <= 0) {
        max_depth = (int)db_get_int(args, "depth");
    }
    int         max_entries = (int)db_get_int(args, "max_entries");
    if (max_entries <= 0) {
        max_entries = (int)db_get_int(args, "limit");
    }
    int         offset = (int)db_get_int(args, "offset");
    if (offset < 1) {
        offset = 1;
    }
    if (max_depth <= 0) {
        max_depth = 2;
    }
    if (max_depth > 4) {
        max_depth = 4;
    }
    if (max_entries <= 0) {
        max_entries = LIST_DIR_DEFAULT_MAX_ENTRIES;
    }
    if (max_entries > 400) {
        max_entries = 400;
    }

    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               (rel_path && rel_path[0]) ? rel_path : ".",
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
    if (stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return ai_tool_json_error("path is not a directory", 0);
    }

    csilk_json_t* entries = csilk_json_array();
    int           seen = 0;
    int           emitted = 0;
    bool          truncated = false;
    int           walk_cap = 2000;
    list_dir_walk_paged(ctx->workspace_root,
                        resolved,
                        1,
                        max_depth,
                        offset,
                        max_entries,
                        walk_cap,
                        &seen,
                        &emitted,
                        &truncated,
                        entries);
    bool has_more = (seen >= offset + max_entries) || truncated;

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "path", make_relative_display(ctx->workspace_root, resolved));
    csilk_json_add_array(res, "entries", entries);
    csilk_json_add_number(res, "offset", (double)offset);
    csilk_json_add_number(res, "limit", (double)max_entries);
    csilk_json_add_number(res, "total_entries", (double)seen);
    csilk_json_add_bool(res, "has_more", has_more);
    csilk_json_add_bool(res, "truncated", has_more);
    return ai_tool_json_serialize_free(res);
}


char*
coding_tool_exec_file_outline(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const csilk_json_t* paths_arr = csilk_json_get_array(args, "paths");
    const char*         single_path = csilk_json_get_string(args, "path");
    int                 max_symbols = (int)db_get_int(args, "max_symbols");
    if (max_symbols <= 0) {
        max_symbols = 120;
    }
    if (max_symbols > 400) {
        max_symbols = 400;
    }

    const char* paths[20];
    size_t      path_count = 0;
    if (paths_arr && csilk_json_is_array(paths_arr)) {
        size_t n = csilk_json_array_size(paths_arr);
        for (size_t i = 0; i < n && path_count < 20; i++) {
            const csilk_json_t* it = csilk_json_array_get(paths_arr, i);
            const char*         p = it ? csilk_json_string_value(it) : NULL;
            if (p && p[0]) {
                paths[path_count++] = p;
            }
        }
    }
    if (path_count == 0 && single_path && single_path[0]) {
        paths[path_count++] = single_path;
    }
    if (path_count == 0) {
        return ai_tool_json_error("paths (array of 1..20 file paths) or path is required", 0);
    }

    csilk_json_t* files_arr = csilk_json_array();
    bool          allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);

    for (size_t i = 0; i < path_count; i++) {
        csilk_json_t* entry = csilk_json_object();
        char          resolved[PATH_MAX];
        char          err_buf[256] = {0};
        if (coding_resolve_path_ex(ctx->workspace_root,
                                   (const char* const*)ctx->extra_writable_dirs,
                                   ctx->extra_writable_dir_count,
                                   paths[i],
                                   false,
                                   allow_outside,
                                   false,
                                   resolved,
                                   sizeof(resolved),
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
            csilk_json_add_string(entry, "path", paths[i]);
            csilk_json_add_string(entry, "error", err_buf[0] ? err_buf : "invalid path");
            csilk_json_array_append(files_arr, entry);
            continue;
        }
        csilk_json_t* syms = NULL;
        int           total_lines = 0;
        bool          truncated = false;
        bool          from_lsp = false;
        if (coding_lsp_document_symbols_if_active(
                ctx->workspace_root, resolved, max_symbols, ctx->cancel_token,
                &syms, &total_lines, &truncated) == 0) {
            from_lsp = true;
        } else if (coding_outline_file(
                resolved, max_symbols, &syms, &total_lines, &truncated, err_buf, sizeof(err_buf)) !=
            0) {
            csilk_json_add_string(entry, "path", make_relative_display(ctx->workspace_root, resolved));
            csilk_json_add_string(entry, "error", err_buf[0] ? err_buf : "outline failed");
            csilk_json_array_append(files_arr, entry);
            continue;
        }
        csilk_json_add_string(entry, "path", make_relative_display(ctx->workspace_root, resolved));
        if (from_lsp) {
            csilk_json_add_string(entry, "source", "lsp");
        }
        csilk_json_add_number(entry, "total_lines", (double)total_lines);
        csilk_json_add_bool(entry, "truncated", truncated);
        csilk_json_add_array(entry, "symbols", syms);
        csilk_json_array_append(files_arr, entry);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "files", files_arr);
    csilk_json_add_number(res, "count", (double)path_count);
    return ai_tool_json_serialize_free(res);
}

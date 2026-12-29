#include "services/ai/coding/tools/coding_tools_fs_priv.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

char*
coding_tools_fs_priv_exec_read_file_indentation(const char*         workspace_root,
                                                const char*         resolved,
                                                FILE*               fp,
                                                int64_t             start_line_fallback,
                                                int64_t             limit_fallback,
                                                const csilk_json_t* ind_obj,
                                                const char*         encoding)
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
        csilk_json_add_string(res, "encoding", encoding ? encoding : "utf-8");
        csilk_json_add_number(res, "anchor_line", 1);
        csilk_json_add_number(res, "start_line", 1);
        csilk_json_add_number(res, "end_line", 0);
        csilk_json_add_number(res, "total_lines", 0);
        csilk_json_add_bool(res, "truncated", false);
        csilk_json_add_string(res, "content", "");
        csilk_json_add_number(res, "next_start_line", 1);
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

    bool   truncated = false;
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
    csilk_json_add_string(res, "encoding", encoding ? encoding : "utf-8");
    csilk_json_add_number(res, "anchor_line", (double)anchor);
    csilk_json_add_number(res, "start_line", (double)(first_out > 0 ? first_out : anchor));
    csilk_json_add_number(res, "end_line", (double)last_out);
    csilk_json_add_number(res, "total_lines", (double)total);
    csilk_json_add_bool(res, "truncated", truncated);
    /* Resume hint: first line after the emitted window. */
    if (truncated && win_end + 1 < total) {
        csilk_json_add_number(res, "next_start_line", (double)(win_end + 2));
    }
    csilk_json_add_string(res, "content", out.data ? out.data : "");
    free(out.data);
    return ai_tool_json_serialize_free(res);
}

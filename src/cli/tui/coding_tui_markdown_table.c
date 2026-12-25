#include "cli/tui/coding_tui_markdown_priv.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

bool
coding_tui_markdown_priv_is_table_sep_line(const char* s, size_t len)
{
    bool saw_dash = false;
    bool saw_pipe = false;
    for (size_t i = 0; i < len; i++) {
        char ch = s[i];
        if (ch == '-') {
            saw_dash = true;
        } else if (ch == '|') {
            saw_pipe = true;
        } else if (ch != ':' && ch != ' ' && ch != '\t' && ch != '\r') {
            return false;
        }
    }
    return saw_dash && saw_pipe;
}

static int
split_md_table_row(const char* line, size_t len, char cells[12][160])
{
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ' || line[len - 1] == '\t')) {
        len--;
    }
    size_t pos = 0;
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) {
        pos++;
    }
    if (pos < len && line[pos] == '|') {
        pos++;
    }
    if (len > pos && line[len - 1] == '|') {
        len--;
    }
    int cols = 0;
    while (pos <= len && cols < 12) {
        const char* bar = memchr(line + pos, '|', len - pos);
        size_t      end = bar ? (size_t)(bar - line) : len;
        size_t      cs = pos;
        size_t      ce = end;
        while (cs < ce && isspace((unsigned char)line[cs])) {
            cs++;
        }
        while (ce > cs && isspace((unsigned char)line[ce - 1])) {
            ce--;
        }
        size_t clen = ce - cs;
        if (clen >= 160) {
            clen = 159;
        }
        memcpy(cells[cols], line + cs, clen);
        cells[cols][clen] = '\0';
        cols++;
        if (!bar) {
            break;
        }
        pos = end + 1;
    }
    return cols;
}

static int
parse_sep_align(const char* cell)
{
    size_t len = strlen(cell);
    if (len == 0) {
        return 0;
    }
    bool left = cell[0] == ':';
    bool right = cell[len - 1] == ':';
    if (left && right) {
        return 1;
    }
    if (right) {
        return 2;
    }
    return 0;
}

static void
format_cell(const char* raw, const char* base, const tui_theme_t* th, sbuf_t* out)
{
    coding_tui_markdown_priv_format_inline(raw ? raw : "", out, th, base);
}

static void
append_spaces(sbuf_t* b, int n)
{
    for (int i = 0; i < n; i++) {
        sb_append_n(b, " ", 1);
    }
}

size_t
coding_tui_markdown_priv_render_table(vlines_t*          vl,
                                      const char*        start,
                                      int                max_cols,
                                      const tui_theme_t* th)
{
    char   rows_cells[64][12][160] = {0};
    int    align[12] = {0};
    int    row_count = 0;
    int    col_count = 0;
    int    col_w[12] = {0};
    size_t consumed = 0;
    const char* p = start;
    while (*p && row_count < 64) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        if (row_count == 1 && coding_tui_markdown_priv_is_table_sep_line(p, len)) {
            char sep_cells[12][160] = {{0}};
            int  nc = split_md_table_row(p, len, sep_cells);
            for (int c = 0; c < nc && c < 12; c++) {
                align[c] = parse_sep_align(sep_cells[c]);
            }
            consumed = nl ? (size_t)((nl + 1) - start) : (size_t)((p + len) - start);
            if (!nl) {
                break;
            }
            p = nl + 1;
            continue;
        }
        if (row_count >= 2 && memchr(p, '|', len) == NULL) {
            break;
        }
        int nc = split_md_table_row(p, len, rows_cells[row_count]);
        if (nc == 0) {
            break;
        }
        if (nc > col_count) {
            col_count = nc;
        }
        row_count++;
        consumed = nl ? (size_t)((nl + 1) - start) : (size_t)((p + len) - start);
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    if (col_count == 0 || row_count == 0) {
        return 0;
    }

    for (int c = 0; c < col_count; c++) {
        int best = 3;
        for (int r = 0; r < row_count; r++) {
            sbuf_t fmt = {0};
            format_cell(rows_cells[r][c], r == 0 ? th->accent_bold : NULL, th, &fmt);
            int w = coding_tui_markdown_priv_visible_width(fmt.data ? fmt.data : "");
            if (w > best) {
                best = w;
            }
            sb_free(&fmt);
        }
        col_w[c] = best;
    }

    int avail = max_cols - 2 - (col_count - 1) * 3;
    if (avail < col_count) {
        avail = col_count;
    }
    int total_w = 0;
    for (int c = 0; c < col_count; c++) {
        if (col_w[c] < 1) {
            col_w[c] = 1;
        }
        total_w += col_w[c];
    }
    while (total_w > avail) {
        int widest = -1;
        for (int c = 0; c < col_count; c++) {
            if (col_w[c] > 1 && (widest < 0 || col_w[c] > col_w[widest])) {
                widest = c;
            }
        }
        if (widest < 0) {
            break;
        }
        col_w[widest]--;
        total_w--;
    }

    for (int r = 0; r < row_count; r++) {
        md_wrap_result_t wr[12] = {{0}};
        int             height = 1;
        for (int c = 0; c < col_count; c++) {
            sbuf_t fmt = {0};
            format_cell(rows_cells[r][c], r == 0 ? th->accent_bold : NULL, th, &fmt);
            coding_tui_markdown_priv_wrap_styled(fmt.data ? fmt.data : "", col_w[c], &wr[c]);
            sb_free(&fmt);
            if (wr[c].count > height) {
                height = wr[c].count;
            }
        }
        for (int line_i = 0; line_i < height; line_i++) {
            sbuf_t ln = {0};
            sb_append(&ln, "  ");
            for (int c = 0; c < col_count; c++) {
                if (c > 0) {
                    sb_append(&ln, ANSI_RESET);
                    sb_append(&ln, th->border_dim);
                    sb_append(&ln, " │ ");
                    sb_append(&ln, ANSI_RESET);
                }
                const char* cell_line =
                    (line_i < wr[c].count && wr[c].lines[line_i]) ? wr[c].lines[line_i] : "";
                int vis = coding_tui_markdown_priv_visible_width(cell_line);
                int pad = col_w[c] - vis;
                if (pad < 0) {
                    pad = 0;
                }
                int pad_left = 0;
                int pad_right = pad;
                if (align[c] == 1) {
                    pad_left = (pad + 1) / 2;
                    pad_right = pad - pad_left;
                } else if (align[c] == 2) {
                    pad_left = pad;
                    pad_right = 0;
                }
                append_spaces(&ln, pad_left);
                sb_append(&ln, cell_line);
                append_spaces(&ln, pad_right);
            }
            sb_append(&ln, ANSI_RESET);
            vl_push_owned(vl, ln.data ? ln.data : strdup(""));
        }
        for (int c = 0; c < col_count; c++) {
            coding_tui_markdown_priv_wrap_result_free(&wr[c]);
        }
        if (r == 0) {
            sbuf_t sep = {0};
            sb_append(&sep, "  ");
            sb_append(&sep, th->border_dim);
            for (int c = 0; c < col_count; c++) {
                if (c > 0) {
                    sb_append(&sep, "─┼─");
                }
                for (int k = 0; k < col_w[c]; k++) {
                    sb_append(&sep, "─");
                }
            }
            sb_append(&sep, ANSI_RESET);
            vl_push_owned(vl, sep.data ? sep.data : strdup(""));
        }
    }
    return consumed;
}

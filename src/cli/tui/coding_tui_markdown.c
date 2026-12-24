#include "cli/tui/coding_tui_priv.h"
#include "cli/config/coding_config.h"
#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

void
tui_render_banner_card(vlines_t* vl, const tui_app_t* app, int max_cols)
{
    const tui_theme_t* th = tui_theme_for_app(app);
    int                inner = max_cols > 6 ? max_cols - 4 : 10;
    if (inner > 74) {
        inner = 74;
    }

    char title_line[160];
    snprintf(title_line, sizeof(title_line), " Welcome to pico-agent TUI ");
    int tw = utf8_display_width(title_line, strlen(title_line));
    if (tw > inner) {
        tw = inner;
    }
    sbuf_t top = {0};
    sb_append(&top, "╭─");
    int tprinted = sb_append_clipped(&top, title_line, inner);
    for (int k = tprinted; k < inner; k++) {
        sb_append(&top, "─");
    }
    sb_append(&top, "─╮");
    vl_push_wrapped(vl, "", th->accent_bold, top.data ? top.data : "╭──╮", max_cols);
    sb_free(&top);

    char model_buf[256];
    snprintf(model_buf,
             sizeof(model_buf),
             "model: %s%s%s%s%s",
             app->provider[0] ? app->provider : "default",
             app->model[0] ? "/" : "",
             app->model[0] ? app->model : "",
             app->reasoning_effort[0] ? "  effort: " : "",
             app->reasoning_effort[0] ? app->reasoning_effort : "");

    char dir_buf[PATH_MAX + 160];
    if (app->git_branch[0]) {
        char dtag[24] = {0};
        if (app->git_dirty_count > 0) {
            snprintf(dtag, sizeof(dtag), "*%d", app->git_dirty_count);
        }
        snprintf(dir_buf, sizeof(dir_buf), "dir:   %s (git:%s%s)", app->workspace_root, app->git_branch, dtag);
    } else {
        snprintf(dir_buf, sizeof(dir_buf), "dir:   %s", app->workspace_root);
    }

    char mode_buf[256];
    const char* wmode = app->enable_web_search ? ai_web_search_get_mode() : "off";
    snprintf(mode_buf,
             sizeof(mode_buf),
             "mode:  %s/%s · approval: %s · web: %s · session: %s",
             ai_sandbox_mode_to_string(app->sandbox),
             tui_sandbox_backend_label(app),
             ai_approval_policy_to_string(app->approval),
             (wmode && wmode[0]) ? wmode : "live",
             app->session_id);

    const char* rows_txt[4] = {
        model_buf,
        dir_buf,
        mode_buf,
        "tips:  Shift+Tab mode · @file · !cmd · /search · /fetch · /tools",
    };
    for (int r = 0; r < 4; r++) {
        sbuf_t ln = {0};
        sb_append(&ln, th->border);
        sb_append(&ln, "│ " ANSI_RESET);
        sb_append(&ln, r == 3 ? th->muted : th->text);
        int w = sb_append_clipped(&ln, rows_txt[r], inner);
        sb_append(&ln, ANSI_RESET);
        for (int sp = w; sp < inner; sp++) {
            sb_append_n(&ln, " ", 1);
        }
        sb_append(&ln, th->border);
        sb_append(&ln, " │" ANSI_RESET);
        vl_push_owned(vl, ln.data ? ln.data : strdup(""));
    }

    sbuf_t bot = {0};
    sb_append(&bot, "╰─");
    for (int k = 0; k < inner; k++) {
        sb_append(&bot, "─");
    }
    sb_append(&bot, "─╯");
    vl_push_wrapped(vl, "", th->border, bot.data ? bot.data : "╰──╯", max_cols);
    sb_free(&bot);
}

void
tui_render_diff_lines(vlines_t* vl, const char* title, const char* diff, int max_cols, bool expand, const tui_theme_t* th)
{
    if (!th) {
        th = tui_theme_get(NULL);
    }
    int added = 0;
    int removed = 0;
    if (diff && diff[0]) {
        const char* cp = diff;
        while (*cp) {
            const char* nl = strchr(cp, '\n');
            if (*cp == '+' && strncmp(cp, "+++", 3) != 0) {
                added++;
            } else if (*cp == '-' && strncmp(cp, "---", 3) != 0) {
                removed++;
            }
            if (!nl) {
                break;
            }
            cp = nl + 1;
        }
    }
    char hdr[224];
    snprintf(hdr,
             sizeof(hdr),
             "╭─ Diff: %s (+%d -%d)",
             title && title[0] ? title : "patch",
             added,
             removed);
    vl_push_wrapped(vl, "", th->accent_bold, hdr, max_cols);
    if (!diff || !diff[0]) {
        vl_push_wrapped(vl, "", th->border_dim, "╰─", max_cols);
        return;
    }
    int         line_count = 0;
    int         limit = expand ? 100000 : 35;
    const char* p = diff;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        if (line_count >= limit) {
            vl_push_wrapped(vl, "│ ", th->muted, "... (truncated — press Ctrl+O to expand)", max_cols);
            break;
        }
        char* line = (char*)malloc(len + 1);
        if (!line) {
            break;
        }
        memcpy(line, p, len);
        line[len] = '\0';
        const char* sty = th->muted;
        if (strncmp(line, "+++", 3) == 0 || strncmp(line, "---", 3) == 0 ||
            strncmp(line, "diff ", 5) == 0) {
            sty = th->text_bold;
        } else if (strncmp(line, "@@", 2) == 0) {
            sty = th->info;
        } else if (line[0] == '+') {
            sty = th->success;
        } else if (line[0] == '-') {
            sty = th->error;
        }
        vl_push_wrapped(vl, "│ ", sty, line, max_cols);
        free(line);
        line_count++;
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    vl_push_wrapped(vl, "", th->border_dim, "╰─", max_cols);
}

static void
format_inline_md(const char* src, sbuf_t* out, const tui_theme_t* th)
{
    size_t len = strlen(src);
    size_t i = 0;
    while (i < len) {
        if (src[i] == '`') {
            const char* close = strchr(src + i + 1, '`');
            if (close && close > src + i + 1) {
                sb_append(out, th->code_key);
                sb_append_n(out, src + i + 1, (size_t)(close - (src + i + 1)));
                sb_append(out, ANSI_RESET);
                i = (size_t)(close - src) + 1;
                continue;
            }
        }
        if (i + 1 < len && src[i] == '*' && src[i + 1] == '*') {
            const char* close = strstr(src + i + 2, "**");
            if (close && close > src + i + 2) {
                sb_append(out, ANSI_BOLD);
                sb_append_n(out, src + i + 2, (size_t)(close - (src + i + 2)));
                sb_append(out, ANSI_RESET);
                i = (size_t)(close - src) + 2;
                continue;
            }
        }
        if (i + 1 < len && src[i] == '~' && src[i + 1] == '~') {
            const char* close = strstr(src + i + 2, "~~");
            if (close && close > src + i + 2) {
                sb_append(out, "\x1b[9m");
                sb_append_n(out, src + i + 2, (size_t)(close - (src + i + 2)));
                sb_append(out, ANSI_RESET);
                i = (size_t)(close - src) + 2;
                continue;
            }
        }
        if (src[i] == '*' && i + 1 < len && !isspace((unsigned char)src[i + 1])) {
            const char* close = strchr(src + i + 1, '*');
            if (close && close > src + i + 1 && !isspace((unsigned char)close[-1])) {
                sb_append(out, "\x1b[3m");
                sb_append_n(out, src + i + 1, (size_t)(close - (src + i + 1)));
                sb_append(out, ANSI_RESET);
                i = (size_t)(close - src) + 1;
                continue;
            }
        }
        if (src[i] == '[') {
            const char* rb = strchr(src + i + 1, ']');
            if (rb && rb > src + i + 1 && rb[1] == '(') {
                const char* rp = strchr(rb + 2, ')');
                if (rp && rp > rb + 2) {
                    sb_append(out, th->accent_bold);
                    sb_append_n(out, src + i + 1, (size_t)(rb - (src + i + 1)));
                    sb_append(out, ANSI_RESET);
                    sb_append(out, th->muted);
                    sb_append(out, " (");
                    sb_append_n(out, rb + 2, (size_t)(rp - (rb + 2)));
                    sb_append(out, ")" ANSI_RESET);
                    i = (size_t)(rp - src) + 1;
                    continue;
                }
            }
        }
        size_t next = utf8_next_char(src, len, i, NULL);
        sb_append_n(out, src + i, next - i);
        i = next;
    }
}

static bool
is_md_table_sep_line(const char* s, size_t len)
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

static size_t
render_md_table(vlines_t* vl, const char* start, int max_cols, const tui_theme_t* th)
{
    /* Collect table lines: header, separator, data rows */
    char   rows_cells[64][12][160];
    int    row_count = 0;
    int    col_count = 0;
    int    col_w[12] = {0};
    size_t consumed = 0;
    const char* p = start;
    while (*p && row_count < 64) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        if (row_count == 1 && is_md_table_sep_line(p, len)) {
            /* skip separator syntax line */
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
        for (int c = 0; c < nc; c++) {
            int w = utf8_display_width(rows_cells[row_count][c], strlen(rows_cells[row_count][c]));
            if (w > col_w[c]) {
                col_w[c] = w;
            }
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

    int avail = max_cols - 4 - (col_count - 1) * 3;
    if (avail < col_count * 2) {
        avail = col_count * 2;
    }
    int total_w = 0;
    for (int c = 0; c < col_count; c++) {
        if (col_w[c] < 1) {
            col_w[c] = 1;
        }
        total_w += col_w[c];
    }
    while (total_w > avail) {
        int widest = 0;
        for (int c = 1; c < col_count; c++) {
            if (col_w[c] > col_w[widest]) {
                widest = c;
            }
        }
        if (col_w[widest] <= 2) {
            break;
        }
        col_w[widest]--;
        total_w--;
    }

    for (int r = 0; r < row_count; r++) {
        sbuf_t ln = {0};
        sb_append(&ln, "  ");
        if (r == 0) {
            sb_append(&ln, th->accent_bold);
        }
        for (int c = 0; c < col_count; c++) {
            if (c > 0) {
                sb_append(&ln, ANSI_RESET);
                sb_append(&ln, th->border_dim);
                sb_append(&ln, " │ " ANSI_RESET);
                if (r == 0) {
                    sb_append(&ln, th->accent_bold);
                }
            }
            const char* cell = (c < 12) ? rows_cells[r][c] : "";
            int         w = sb_append_clipped(&ln, cell, col_w[c]);
            for (int sp = w; sp < col_w[c]; sp++) {
                sb_append_n(&ln, " ", 1);
            }
        }
        sb_append(&ln, ANSI_RESET);
        vl_push_owned(vl, ln.data ? ln.data : strdup(""));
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

static bool
is_code_keyword(const char* word, size_t len)
{
    static const char* const k_kw[] = {
        "if",     "else",      "for",    "while",   "do",     "switch",   "case",
        "default","break",     "continue","return", "struct", "union",    "enum",
        "typedef","sizeof",    "const",  "static",  "extern", "inline",   "volatile",
        "void",   "char",      "short",  "int",     "long",   "float",    "double",
        "bool",   "size_t",    "uint8_t","uint16_t","uint32_t","uint64_t","int64_t",
        "true",   "false",     "NULL",   "nullptr", "fn",     "let",      "mut",
        "pub",    "use",       "mod",    "impl",    "trait",  "match",    "def",
        "class",  "import",    "from",   "as",      "with",   "try",      "except",
        "finally","raise",     "yield",  "lambda",  "None",   "True",     "False",
        "function","var",      "async",  "await",   "export", "interface","type",
        "package","func",      "go",     "defer",   "chan",   "select",   "SELECT",
        "FROM",   "WHERE",     "INSERT", "UPDATE",  "DELETE", NULL,
    };
    for (int i = 0; k_kw[i]; i++) {
        if (strlen(k_kw[i]) == len && strncmp(word, k_kw[i], len) == 0) {
            return true;
        }
    }
    return false;
}

static bool
lang_uses_hash_comment(const char* lang)
{
    if (!lang || !lang[0]) {
        return false;
    }
    return strcmp(lang, "py") == 0 || strcmp(lang, "python") == 0 ||
           strcmp(lang, "sh") == 0 || strcmp(lang, "bash") == 0 ||
           strcmp(lang, "zsh") == 0 || strcmp(lang, "yaml") == 0 ||
           strcmp(lang, "yml") == 0 || strcmp(lang, "toml") == 0 ||
           strcmp(lang, "rb") == 0 || strcmp(lang, "ruby") == 0 ||
           strcmp(lang, "makefile") == 0 || strcmp(lang, "cmake") == 0;
}

static void
format_code_line(const char* line, const char* lang, sbuf_t* out, const tui_theme_t* th)
{
    sbuf_t clean = {0};
    tui_sanitize_plain(line ? line : "", line ? strlen(line) : 0, &clean, false);
    const char* s = clean.data ? clean.data : "";
    size_t      len = clean.len;
    size_t      i = 0;
    bool        is_sql_lua = (lang && (strcmp(lang, "sql") == 0 || strcmp(lang, "lua") == 0));
    bool        hash_cmt = lang_uses_hash_comment(lang);
    bool        is_json = (lang && strcmp(lang, "json") == 0);

    while (i < len && (s[i] == ' ' || s[i] == '\t')) {
        sb_append_n(out, s + i, 1);
        i++;
    }
    if (i < len && s[i] == '#' && !hash_cmt) {
        size_t start = i++;
        while (i < len && (isalpha((unsigned char)s[i]) || s[i] == '_')) {
            i++;
        }
        sb_append(out, th->code_number);
        sb_append_n(out, s + start, i - start);
        sb_append(out, ANSI_RESET);
    }

    while (i < len) {
        char c = s[i];
        if ((c == '/' && i + 1 < len && s[i + 1] == '/') ||
            (c == '#' && hash_cmt) ||
            (is_sql_lua && c == '-' && i + 1 < len && s[i + 1] == '-')) {
            sb_append(out, th->code_comment);
            sb_append_n(out, s + i, len - i);
            sb_append(out, ANSI_RESET);
            break;
        }
        if (c == '"' || c == '\'' || c == '`') {
            char   q = c;
            size_t start = i++;
            while (i < len) {
                if (s[i] == '\\' && i + 1 < len) {
                    i += 2;
                    continue;
                }
                if (s[i] == q) {
                    i++;
                    break;
                }
                i++;
            }
            bool key_col = false;
            if (is_json && q == '"') {
                size_t k = i;
                while (k < len && s[k] == ' ') {
                    k++;
                }
                if (k < len && s[k] == ':') {
                    key_col = true;
                }
            }
            sb_append(out, key_col ? th->code_key : th->code_string);
            sb_append_n(out, s + start, i - start);
            sb_append(out, ANSI_RESET);
            continue;
        }
        if (isdigit((unsigned char)c)) {
            size_t start = i++;
            if (c == '0' && i < len && (s[i] == 'x' || s[i] == 'X')) {
                i++;
                while (i < len && isxdigit((unsigned char)s[i])) {
                    i++;
                }
            } else {
                while (i < len && (isdigit((unsigned char)s[i]) || s[i] == '.')) {
                    i++;
                }
            }
            sb_append(out, th->code_number);
            sb_append_n(out, s + start, i - start);
            sb_append(out, ANSI_RESET);
            continue;
        }
        if (isalpha((unsigned char)c) || c == '_') {
            size_t start = i++;
            while (i < len && (isalnum((unsigned char)s[i]) || s[i] == '_')) {
                i++;
            }
            if (is_code_keyword(s + start, i - start)) {
                sb_append(out, th->code_keyword);
                sb_append_n(out, s + start, i - start);
                sb_append(out, ANSI_RESET);
            } else {
                sb_append(out, th->code_plain);
                sb_append_n(out, s + start, i - start);
                sb_append(out, ANSI_RESET);
            }
            continue;
        }
        sb_append(out, th->code_plain);
        sb_append_n(out, s + i, 1);
        sb_append(out, ANSI_RESET);
        i++;
    }
    sb_free(&clean);
}

static void
tui_md_sanitize_single_line(const char* src, sbuf_t* out)
{
    sbuf_t clean = {0};
    tui_sanitize_plain(src ? src : "", src ? strlen(src) : 0, &clean, true);
    const char* s = clean.data ? clean.data : "";
    bool        in_sp = true;
    for (size_t i = 0; i < clean.len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!in_sp) {
                sb_append_n(out, " ", 1);
                in_sp = true;
            }
        } else {
            sb_append_n(out, s + i, 1);
            in_sp = false;
        }
    }
    while (out->len > 0 && out->data && out->data[out->len - 1] == ' ') {
        out->len--;
        out->data[out->len] = '\0';
    }
    sb_free(&clean);
}

void
tui_render_plan_lines(vlines_t* vl, const char* plan_json, int max_cols, const tui_theme_t* th)
{
    if (!th) {
        th = tui_theme_get(NULL);
    }
    csilk_json_t*       parsed = (plan_json && plan_json[0]) ? csilk_json_parse(plan_json) : NULL;
    const char*         expl = (parsed && csilk_json_is_object(parsed))
                                   ? csilk_json_get_string(parsed, "explanation")
                                   : NULL;
    const csilk_json_t* arr = (parsed && csilk_json_is_object(parsed))
                                  ? csilk_json_get_array(parsed, "plan")
                                  : NULL;
    size_t total = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
    size_t done = 0;
    for (size_t i = 0; i < total; i++) {
        const csilk_json_t* it = csilk_json_array_get(arr, i);
        const char*         st = it ? csilk_json_get_string(it, "status") : NULL;
        if (st && strcmp(st, "completed") == 0) {
            done++;
        }
    }

    sbuf_t hdr = {0};
    if (total > 0) {
        sb_printf(&hdr, "╭─ Plan (%zu/%zu)", done, total);
    } else {
        sb_append(&hdr, "╭─ Plan");
    }
    if (expl && expl[0]) {
        sbuf_t expl_clean = {0};
        tui_md_sanitize_single_line(expl, &expl_clean);
        if (expl_clean.len > 0) {
            sb_append(&hdr, " · ");
            sb_append_clipped_ellipsis(&hdr, expl_clean.data, 120);
        }
        sb_free(&expl_clean);
    }
    vl_push_wrapped_cont(vl, "  ", "    ", th->accent_bold, hdr.data ? hdr.data : "╭─ Plan", max_cols);
    sb_free(&hdr);

    if (arr && csilk_json_is_array(arr)) {
        for (size_t i = 0; i < total; i++) {
            const csilk_json_t* it = csilk_json_array_get(arr, i);
            const char*         step = it ? csilk_json_get_string(it, "step") : "";
            const char*         st = it ? csilk_json_get_string(it, "status") : "pending";
            sbuf_t              sclean = {0};
            tui_md_sanitize_single_line(step ? step : "", &sclean);
            sbuf_t styled = {0};
            if (st && strcmp(st, "completed") == 0) {
                sb_append(&styled, th->muted);
                sb_append(&styled, sclean.data ? sclean.data : "");
                sb_append(&styled, ANSI_RESET);
                vl_push_wrapped_styled_cont(vl, "  │ ✔ ", "  │   ", th->success, styled.data ? styled.data : "", max_cols);
            } else if (st && strcmp(st, "in_progress") == 0) {
                sb_append(&styled, th->text_bold);
                sb_append(&styled, sclean.data ? sclean.data : "");
                sb_append(&styled, ANSI_RESET);
                vl_push_wrapped_styled_cont(vl, "  │ ▶ ", "  │   ", th->accent_bold, styled.data ? styled.data : "", max_cols);
            } else {
                sb_append(&styled, th->muted);
                sb_append(&styled, sclean.data ? sclean.data : "");
                sb_append(&styled, ANSI_RESET);
                vl_push_wrapped_styled_cont(vl, "  │ ○ ", "  │   ", th->muted, styled.data ? styled.data : "", max_cols);
            }
            sb_free(&styled);
            sb_free(&sclean);
        }
    }
    vl_push_wrapped(vl, "  ", th->border_dim, "╰─", max_cols);
    csilk_json_free(parsed);
}

static void
render_mermaid_source_fallback(vlines_t* vl, const char* src, size_t len, int max_cols,
                               const tui_theme_t* th)
{
    vl_push_wrapped(vl, "  ", th->border_dim, "╭─ mermaid", max_cols);
    size_t pos = 0;
    while (pos < len) {
        const char* nl = memchr(src + pos, '\n', len - pos);
        size_t      ll = nl ? (size_t)(nl - (src + pos)) : len - pos;
        char*       line = (char*)malloc(ll + 1);
        if (!line) {
            break;
        }
        memcpy(line, src + pos, ll);
        line[ll] = '\0';
        sbuf_t cstyled = {0};
        format_code_line(line, "mermaid", &cstyled, th);
        vl_push_wrapped_styled(vl, "  │ ", th->border_dim, cstyled.data ? cstyled.data : "", max_cols);
        sb_free(&cstyled);
        free(line);
        if (!nl) {
            break;
        }
        pos = (size_t)(nl - src) + 1;
    }
    vl_push_wrapped(vl, "  ", th->border_dim, "╰─", max_cols);
}

static void
render_mermaid_fence(vlines_t* vl, const char* src, size_t len, bool complete, int max_cols,
                     const tui_theme_t* th)
{
    tui_mermaid_result_t r = {0};
    if (src && len > 0 &&
        tui_mermaid_render(src, len, max_cols, th, complete, &r) && r.count > 0) {
        char hdr[96];
        snprintf(hdr, sizeof(hdr), "╭─ mermaid · %.24s", r.type);
        vl_push_wrapped(vl, "  ", th->border_dim, hdr, max_cols);
        for (size_t i = 0; i < r.count; i++) {
            if (r.lines[i]) {
                char* owned = r.lines[i];
                r.lines[i] = NULL;
                vl_push_owned(vl, owned);
            }
        }
        vl_push_wrapped(vl, "  ", th->border_dim, "╰─", max_cols);
        tui_mermaid_result_free(&r);
        return;
    }
    tui_mermaid_result_free(&r);
    render_mermaid_source_fallback(vl, src ? src : "", len, max_cols, th);
}

void
tui_render_assistant_markdown(vlines_t* vl, const char* text, int max_cols, bool show_header, const tui_theme_t* th)
{
    if (!text) {
        return;
    }
    if (!th) {
        th = tui_theme_get(NULL);
    }
    const char* chk = text;
    while (*chk == ' ' || *chk == '\t' || *chk == '\r' || *chk == '\n') {
        chk++;
    }
    if (*chk == '\0') {
        return;
    }
    if (show_header) {
        vl_push_wrapped(vl, "", th->agent, "◆ Agent", max_cols);
    }
    bool        in_code = false;
    bool        in_mermaid = false;
    sbuf_t      mcode = {0};
    bool        has_content = false;
    bool        pending_blank = false;
    char        code_lang[32] = {0};
    const char* p = text;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        if (!in_code) {
            bool is_blank = true;
            for (size_t bi = 0; bi < len; bi++) {
                if (p[bi] != ' ' && p[bi] != '\t' && p[bi] != '\r') {
                    is_blank = false;
                    break;
                }
            }
            if (is_blank) {
                if (has_content) {
                    pending_blank = true;
                }
                if (!nl) {
                    break;
                }
                p = nl + 1;
                continue;
            }
        }
        if (!in_code && nl && memchr(p, '|', len) != NULL) {
            const char* next_ln = nl + 1;
            const char* next_nl = strchr(next_ln, '\n');
            size_t      next_len = next_nl ? (size_t)(next_nl - next_ln) : strlen(next_ln);
            if (is_md_table_sep_line(next_ln, next_len)) {
                if (pending_blank) {
                    vl_push_owned(vl, strdup(""));
                    pending_blank = false;
                }
                size_t used = render_md_table(vl, p, max_cols, th);
                if (used > 0) {
                    has_content = true;
                    p += used;
                    continue;
                }
            }
        }
        if (pending_blank) {
            vl_push_owned(vl, strdup(""));
            pending_blank = false;
        }
        has_content = true;
        char* line = (char*)malloc(len + 1);
        if (!line) {
            break;
        }
        memcpy(line, p, len);
        line[len] = '\0';
        if (strncmp(line, "```", 3) == 0) {
            if (!in_code) {
                in_code = true;
                code_lang[0] = '\0';
                const char* lp = line + 3;
                while (*lp == ' ' || *lp == '\t') {
                    lp++;
                }
                size_t li = 0;
                while (*lp && !isspace((unsigned char)*lp) && li + 1 < sizeof(code_lang)) {
                    code_lang[li++] = (char)tolower((unsigned char)*lp++);
                }
                code_lang[li] = '\0';
                if (strcmp(code_lang, "mermaid") == 0) {
                    in_mermaid = true;
                    mcode = (sbuf_t){0};
                } else {
                    char hdr[96];
                    snprintf(hdr, sizeof(hdr), "╭─ %.64s", code_lang[0] ? code_lang : "code");
                    vl_push_wrapped(vl, "  ", th->border_dim, hdr, max_cols);
                }
            } else {
                in_code = false;
                code_lang[0] = '\0';
                if (in_mermaid) {
                    in_mermaid = false;
                    render_mermaid_fence(vl, mcode.data, mcode.len, true, max_cols, th);
                    sb_free(&mcode);
                    mcode = (sbuf_t){0};
                } else {
                    vl_push_wrapped(vl, "  ", th->border_dim, "╰─", max_cols);
                }
            }
        } else if (in_code) {
            if (in_mermaid) {
                sb_append_n(&mcode, line, len);
                sb_append(&mcode, "\n");
            } else {
                sbuf_t cstyled = {0};
                format_code_line(line, code_lang, &cstyled, th);
                vl_push_wrapped_styled(vl, "  │ ", th->border_dim, cstyled.data ? cstyled.data : "", max_cols);
                sb_free(&cstyled);
            }
        } else if (line[0] == '#') {
            vl_push_wrapped(vl, "  ", th->accent_bold, line, max_cols);
        } else if ((strcmp(line, "---") == 0 || strcmp(line, "***") == 0 ||
                    strcmp(line, "___") == 0)) {
            int    rw = max_cols > 8 ? max_cols - 4 : 4;
            sbuf_t rule = {0};
            for (int r = 0; r < rw; r++) {
                sb_append(&rule, "─");
            }
            vl_push_wrapped(vl, "  ", th->divider, rule.data ? rule.data : "────", max_cols);
            sb_free(&rule);
        } else if (line[0] == '>' && (line[1] == ' ' || line[1] == '\0')) {
            sbuf_t styled = {0};
            format_inline_md(line[1] ? line + 2 : "", &styled, th);
            vl_push_wrapped_styled(vl, "  ▎ ", th->border_dim, styled.data ? styled.data : "", max_cols);
            sb_free(&styled);
        } else if ((line[0] == '-' || line[0] == '*') && line[1] == ' ') {
            sbuf_t styled = {0};
            format_inline_md(line + 2, &styled, th);
            vl_push_wrapped_styled_cont(vl, "  • ", "    ", th->accent, styled.data ? styled.data : "", max_cols);
            sb_free(&styled);
        } else if (isdigit((unsigned char)line[0])) {
            size_t di = 0;
            while (isdigit((unsigned char)line[di]) && di < 6) {
                di++;
            }
            if (di > 0 && line[di] == '.' && line[di + 1] == ' ') {
                char pfx[16];
                char cpfx[16];
                int  plen = snprintf(pfx, sizeof(pfx), "  %.*s. ", (int)di, line);
                if (plen < 0) {
                    plen = 0;
                }
                if ((size_t)plen >= sizeof(cpfx)) {
                    plen = (int)sizeof(cpfx) - 1;
                }
                memset(cpfx, ' ', (size_t)plen);
                cpfx[plen] = '\0';
                sbuf_t styled = {0};
                format_inline_md(line + di + 2, &styled, th);
                vl_push_wrapped_styled_cont(vl, pfx, cpfx, th->accent, styled.data ? styled.data : "", max_cols);
                sb_free(&styled);
            } else {
                sbuf_t styled = {0};
                format_inline_md(line, &styled, th);
                vl_push_wrapped_styled(vl, "  ", "", styled.data ? styled.data : "", max_cols);
                sb_free(&styled);
            }
        } else {
            sbuf_t styled = {0};
            format_inline_md(line, &styled, th);
            vl_push_wrapped_styled(vl, "  ", "", styled.data ? styled.data : "", max_cols);
            sb_free(&styled);
        }
        free(line);
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    if (in_mermaid) {
        render_mermaid_fence(vl, mcode.data, mcode.len, false, max_cols, th);
        sb_free(&mcode);
        mcode = (sbuf_t){0};
    }
}

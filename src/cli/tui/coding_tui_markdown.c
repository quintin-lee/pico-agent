#include "cli/tui/coding_tui_markdown_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    tui_code_render_block(vl, src ? src : "", len, "mermaid", complete, max_cols, th);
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
            if (coding_tui_markdown_priv_is_table_sep_line(next_ln, next_len)) {
                if (pending_blank) {
                    vl_push_owned(vl, strdup(""));
                    pending_blank = false;
                }
                size_t used = coding_tui_markdown_priv_render_table(vl, p, max_cols, th);
                if (used > 0) {
                    has_content = true;
                    p += used;
                    continue;
                }
            }
        }
        bool had_content = has_content;
        bool had_pending = pending_blank;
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
        size_t heading_off = 0;
        size_t heading_len = 0;
        int    heading_level = 0;
        if (!in_code) {
            heading_level = coding_tui_markdown_priv_parse_heading(line, len, &heading_off, &heading_len);
        }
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
                in_mermaid = strcmp(code_lang, "mermaid") == 0;
                mcode = (sbuf_t){0};
            } else {
                in_code = false;
                if (in_mermaid) {
                    render_mermaid_fence(vl, mcode.data, mcode.len, true, max_cols, th);
                } else {
                    tui_code_render_block(vl, mcode.data, mcode.len, code_lang, true, max_cols, th);
                }
                in_mermaid = false;
                code_lang[0] = '\0';
                sb_free(&mcode);
                mcode = (sbuf_t){0};
            }
        } else if (in_code) {
            sb_append_n(&mcode, line, len);
            sb_append(&mcode, "\n");
        } else if (heading_level > 0) {
            if (had_content && !had_pending) {
                vl_push_owned(vl, strdup(""));
            }
            coding_tui_markdown_priv_render_heading(vl,
                                                    line,
                                                    heading_level,
                                                    heading_off,
                                                    heading_len,
                                                    max_cols,
                                                    th);
            pending_blank = true;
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
            coding_tui_markdown_priv_format_inline(line[1] ? line + 2 : "", &styled, th, NULL);
            vl_push_wrapped_styled(vl, "  ▎ ", th->border_dim, styled.data ? styled.data : "", max_cols);
            sb_free(&styled);
        } else if ((line[0] == '-' || line[0] == '*') && line[1] == ' ') {
            sbuf_t styled = {0};
            coding_tui_markdown_priv_format_inline(line + 2, &styled, th, NULL);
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
                coding_tui_markdown_priv_format_inline(line + di + 2, &styled, th, NULL);
                vl_push_wrapped_styled_cont(vl, pfx, cpfx, th->accent, styled.data ? styled.data : "", max_cols);
                sb_free(&styled);
            } else {
                sbuf_t styled = {0};
                coding_tui_markdown_priv_format_inline(line, &styled, th, NULL);
                vl_push_wrapped_styled(vl, "  ", "", styled.data ? styled.data : "", max_cols);
                sb_free(&styled);
            }
        } else {
            sbuf_t styled = {0};
            coding_tui_markdown_priv_format_inline(line, &styled, th, NULL);
            vl_push_wrapped_styled(vl, "  ", "", styled.data ? styled.data : "", max_cols);
            sb_free(&styled);
        }
        free(line);
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    if (in_code) {
        if (in_mermaid) {
            render_mermaid_fence(vl, mcode.data, mcode.len, false, max_cols, th);
        } else {
            tui_code_render_block(vl, mcode.data, mcode.len, code_lang, false, max_cols, th);
        }
        sb_free(&mcode);
        mcode = (sbuf_t){0};
    }
}

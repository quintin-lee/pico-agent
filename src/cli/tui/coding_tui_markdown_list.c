#include "cli/tui/coding_tui_markdown_list_priv.h"

#include <stdlib.h>
#include <string.h>

#define MD_LIST_MAX_LEVELS 5

size_t
coding_tui_markdown_priv_render_list(vlines_t*          vl,
                                     const char*        start,
                                     int                max_cols,
                                     const tui_theme_t* th)
{
    const char* p = start;
    bool        have_item = false;
    bool        emitted_any = false;
    int         base_indent = 0;
    int         stack[MD_LIST_MAX_LEVELS] = {0};
    int         top = 0;
    char        cur_cpfx[64] = "    ";

    while (*p) {
        size_t len = 0;
        size_t span = coding_tui_markdown_priv_list_line_span(p, &len);
        len = coding_tui_markdown_priv_list_trim_cr(p, len);
        if (coding_tui_markdown_priv_list_is_blank(p, len)) {
            const char* q = p;
            while (*q) {
                size_t qlen = 0;
                size_t qspan = coding_tui_markdown_priv_list_line_span(q, &qlen);
                qlen = coding_tui_markdown_priv_list_trim_cr(q, qlen);
                if (!coding_tui_markdown_priv_list_is_blank(q, qlen)) {
                    break;
                }
                if (qspan == 0 || q[qspan - 1] != '\n') {
                    q += qspan;
                    break;
                }
                q += qspan;
            }
            if (!*q) {
                break;
            }
            size_t qlen = 0;
            size_t qspan = coding_tui_markdown_priv_list_line_span(q, &qlen);
            qlen = coding_tui_markdown_priv_list_trim_cr(q, qlen);
            md_list_marker_t nm;
            bool             next_marker = coding_tui_markdown_priv_list_parse_marker(q, qlen, &nm);
            bool             keep_blank = false;
            if (next_marker) {
                keep_blank = nm.indent >= base_indent;
            } else {
                size_t qpos = 0;
                int    qind = coding_tui_markdown_priv_list_indent(q, qlen, &qpos);
                keep_blank = qind > base_indent &&
                             !coding_tui_markdown_priv_list_is_block_starter(q, qspan, qlen, qpos);
            }
            if (!keep_blank) {
                break;
            }
            if (have_item && emitted_any) {
                vl_push_owned(vl, strdup(""));
            }
            p = q;
            continue;
        }

        md_list_marker_t m;
        if (coding_tui_markdown_priv_list_parse_marker(p, len, &m)) {
            if (!have_item) {
                base_indent = m.indent;
                stack[0] = m.indent;
                top = 0;
            } else {
                if (m.indent < base_indent) {
                    break;
                }
                if (m.indent > stack[top]) {
                    if (top + 1 < MD_LIST_MAX_LEVELS) {
                        top++;
                        stack[top] = m.indent;
                    }
                } else if (m.indent < stack[top]) {
                    while (top > 0 && m.indent < stack[top]) {
                        top--;
                    }
                    if (m.indent > stack[top] && top + 1 < MD_LIST_MAX_LEVELS) {
                        top++;
                        stack[top] = m.indent;
                    }
                }
            }
            char pfx[64];
            coding_tui_markdown_priv_list_build_prefix(&m, top, pfx, sizeof(pfx));
            coding_tui_markdown_priv_list_make_cont_prefix(pfx, cur_cpfx, sizeof(cur_cpfx));
            const char* psty = th->accent;
            if (!m.ordered && m.task) {
                psty = m.task_state == ' ' ? th->muted : th->success;
            }
            sbuf_t styled = {0};
            size_t content_len = len > m.content_off ? len - m.content_off : 0;
            coding_tui_markdown_priv_list_format_slice(p + m.content_off, content_len, &styled, th);
            vl_push_wrapped_styled_cont(vl,
                                        pfx,
                                        cur_cpfx,
                                        psty,
                                        styled.data ? styled.data : "",
                                        max_cols);
            sb_free(&styled);
            have_item = true;
            emitted_any = true;
        } else {
            if (!have_item) {
                break;
            }
            size_t pos = 0;
            int    ind = coding_tui_markdown_priv_list_indent(p, len, &pos);
            if (ind <= base_indent &&
                coding_tui_markdown_priv_list_is_block_starter(p, span, len, pos)) {
                break;
            }
            if (!coding_tui_markdown_priv_list_is_blank(p, len)) {
                sbuf_t styled = {0};
                coding_tui_markdown_priv_list_format_slice(p + pos, len > pos ? len - pos : 0, &styled, th);
                vl_push_wrapped_styled_cont(vl,
                                            cur_cpfx,
                                            cur_cpfx,
                                            "",
                                            styled.data ? styled.data : "",
                                            max_cols);
                sb_free(&styled);
                emitted_any = true;
            }
        }
        if (span == 0 || p[span - 1] != '\n') {
            p += span;
            break;
        }
        p += span;
    }
    return (size_t)(p - start);
}

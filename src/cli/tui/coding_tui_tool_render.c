/* coding_tui_tool_render.c — tool entry output preview (folded/expanded).
 * The header line lives in coding_tui_tool_render_header.c. */

#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_tool_render_header_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
push_preview_lines(vlines_t*          vl,
                   const char*        text,
                   size_t             len,
                   bool*              used_elbow,
                   int                cols,
                   const tui_theme_t* th)
{
    const char* p = text;
    const char* end = text + len;
    while (p < end) {
        const char* nl = (const char*)memchr(p, '\n', (size_t)(end - p));
        size_t      ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        const char* pfx = (*used_elbow) ? "    │  " : "    ⎿  ";
        *used_elbow = true;
        char* tmp = (char*)malloc(ll + 1);
        if (!tmp) {
            break;
        }
        memcpy(tmp, p, ll);
        tmp[ll] = '\0';
        vl_push_wrapped_cont(vl, pfx, "    │  ", th->muted, tmp, cols);
        free(tmp);
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
}

void
tui_render_tool_entry(const tui_app_t*   app,
                      const tui_entry_t* e,
                      vlines_t*          vl,
                      int                cols,
                      bool               expand,
                      const tui_theme_t* th)
{
    tui_tool_render_header(app, vl, e, cols, expand, th);
    bool used_elbow = false;

    if (e->done && e->is_err && e->text.data && e->text.len > 0 && !e->shell_ok) {
        vl_push_wrapped_cont(vl, "    ⎿  ", "       ", th->error, e->text.data, cols);
        used_elbow = true;
    }

    /* Successful shell commands stay folded to one compact hint line so the
     * transcript remains scannable; Ctrl+O reveals the full stdout. Failures
     * keep the tail preview path (and expanded mode shows everything). */
    const bool shell_collapsed = e->shell_ok && e->done && !e->is_err && e->output.len > 0;

    if (e->output.data && e->output.len > 0 &&
        (expand || e->is_err || !e->done || e->always_preview || shell_collapsed)) {
        const char* op = e->output.data;
        size_t      olen = e->output.len;
        if (shell_collapsed && !expand) {
            int  lines = tui_tool_render_count_lines(op, olen);
            char mmsg[96];
            snprintf(mmsg,
                     sizeof(mmsg),
                     "... (%d %s hidden — Ctrl+O expand)",
                     lines,
                     lines == 1 ? "line" : "lines");
            vl_push_wrapped(vl, "    ⎿  ", th->muted, mmsg, cols);
        } else if (e->always_preview && !expand && !e->is_err && e->done) {
            int    max_head = 10;
            int    nl_seen = 0;
            size_t head_end = 0;
            while (head_end < olen) {
                if (op[head_end] == '\n') {
                    nl_seen++;
                    if (nl_seen >= max_head) {
                        break;
                    }
                }
                head_end++;
            }
            if (head_end < olen) {
                int hidden = tui_tool_render_count_lines(op + head_end, olen - head_end);
                push_preview_lines(vl, op, head_end, &used_elbow, cols, th);
                char mmsg[96];
                snprintf(mmsg, sizeof(mmsg), "... (+%d lines, more hidden — Ctrl+O expand)", hidden);
                vl_push_wrapped(vl, "    │  ", th->muted, mmsg, cols);
            } else {
                push_preview_lines(vl, op, olen, &used_elbow, cols, th);
            }
        } else if (!expand) {
            int    max_tail = e->is_err ? 8 : 4;
            int    nl_seen = 0;
            size_t tail_start = olen;
            while (tail_start > 0) {
                tail_start--;
                if (op[tail_start] == '\n') {
                    nl_seen++;
                    if (nl_seen >= max_tail + 1) {
                        tail_start++;
                        break;
                    }
                }
            }
            if (tail_start > 0) {
                int hidden = tui_tool_render_count_lines(op, tail_start);
                char mmsg[96];
                snprintf(mmsg,
                         sizeof(mmsg),
                         "... (%d earlier lines hidden — Ctrl+O expand)",
                         hidden);
                vl_push_wrapped(vl, used_elbow ? "    │  " : "    ⎿  ", th->muted, mmsg, cols);
                used_elbow = true;
            }
            push_preview_lines(vl, op + tail_start, olen - tail_start, &used_elbow, cols, th);
        } else {
            push_preview_lines(vl, op, olen, &used_elbow, cols, th);
        }
    }
}
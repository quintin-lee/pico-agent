#include "cli/tui/coding_tui_render_priv.h"

#include <stdio.h>

int
coding_tui_render_priv_build_composer_lines(const char*                    buf,
                                            size_t                         blen,
                                            size_t                         cur,
                                            int                            avail,
                                            coding_tui_render_comp_line_t* lines,
                                            int                            max_lines,
                                            int*                           out_cur_line,
                                            int*                           out_cur_col)
{
    int count = 0;
    int cur_line = 0;
    int cur_col = 0;
    if (avail < 4) {
        avail = 4;
    }
    if (!buf || blen == 0) {
        lines[0] = (coding_tui_render_comp_line_t){0, 0};
        if (out_cur_line) {
            *out_cur_line = 0;
        }
        if (out_cur_col) {
            *out_cur_col = 0;
        }
        return 1;
    }

    size_t pos = 0;
    while (pos <= blen && count < max_lines) {
        size_t lstart = pos;
        int    col = 0;
        while (pos < blen) {
            if (buf[pos] == '\n') {
                break;
            }
            int    cw = 0;
            size_t next = utf8_next_char(buf, blen, pos, &cw);
            if (next <= pos) {
                break;
            }
            if (col > 0 && col + cw > avail) {
                break;
            }
            if (pos == cur) {
                cur_line = count;
                cur_col = col;
            }
            col += cw;
            pos = next;
        }
        if (pos == cur) {
            cur_line = count;
            cur_col = col;
        }
        lines[count++] = (coding_tui_render_comp_line_t){lstart, pos};
        if (pos >= blen) {
            break;
        }
        if (buf[pos] == '\n') {
            pos++;
            if (pos == blen && count < max_lines) {
                lines[count] = (coding_tui_render_comp_line_t){blen, blen};
                if (cur == blen) {
                    cur_line = count;
                    cur_col = 0;
                }
                count++;
                break;
            }
        }
    }
    if (count == 0) {
        lines[0] = (coding_tui_render_comp_line_t){0, 0};
        count = 1;
    }
    if (cur_line >= count) {
        cur_line = count - 1;
    }
    if (cur_col > avail) {
        cur_col = avail;
    }
    if (out_cur_line) {
        *out_cur_line = cur_line;
    }
    if (out_cur_col) {
        *out_cur_col = cur_col;
    }
    return count;
}

void
coding_tui_render_priv_append_composer(sbuf_t*                              frame,
                                       const tui_app_t*                     app,
                                       const tui_theme_t*                   th,
                                       int                                  comp_sep_rows,
                                       int                                  vis_clines,
                                       int                                  comp_scroll,
                                       int                                  total_clines,
                                       const coding_tui_render_comp_line_t* clines,
                                       const char*                          prompt_pfx,
                                       int                                  pfx_w,
                                       const char*                          comp_text,
                                       size_t                               comp_len,
                                       int                                  comp_avail,
                                       bool                                 ap_pending,
                                       bool                                 ui_pending,
                                       bool                                 running,
                                       int                                  rows,
                                       int                                  cols,
                                       int*                                 cur_row,
                                       int*                                 out_first_comp_row)
{
    /* Composer separator */
    if (comp_sep_rows && *cur_row <= rows) {
        sb_printf(frame, "\x1b[%d;1H\x1b[2K", (*cur_row)++);
        sb_append(frame, th->divider);
        for (int i = 0; i < cols; i++) {
            sb_append(frame, "─");
        }
        sb_append(frame, ANSI_RESET);
    }

    /* Composer prompt lines (tabs expanded identically to build_composer_lines) */
    *out_first_comp_row = *cur_row;
    const char* inp_buf = comp_text;
    for (int r = 0; r < vis_clines && *cur_row <= rows; r++) {
        sb_printf(frame, "\x1b[%d;1H\x1b[2K", (*cur_row)++);
        int         li = comp_scroll + r;
        const char* pcolor = (ap_pending || ui_pending)
                                 ? th->warning
                                 : (app->sandbox == AI_SANDBOX_READ_ONLY
                                        ? th->info
                                        : (app->approval == AI_APPROVAL_NEVER ? th->secondary : th->accent));
        if (r == 0) {
            sb_printf(frame, ANSI_BOLD "%s", pcolor);
            sb_append_clipped(frame, prompt_pfx, pfx_w);
            sb_append(frame, ANSI_RESET);
        } else {
            for (int sp = 0; sp < pfx_w; sp++) {
                sb_append_n(frame, " ", 1);
            }
        }
        if (li >= 0 && li < total_clines) {
            if (r == 0 && total_clines == 1 && comp_len == 0 && !ap_pending && !ui_pending && !running) {
                sb_append(frame, th->muted);
                sb_append_clipped(frame, "Ask anything · @file · $skill · !cmd · /help", comp_avail);
                sb_append(frame, ANSI_RESET);
            } else {
                sbuf_t seg = {0};
                tui_sanitize_plain(inp_buf + clines[li].start,
                                   clines[li].end - clines[li].start,
                                   &seg,
                                   false);
                if (seg.data) {
                    sb_append_clipped(frame, seg.data, comp_avail);
                }
                sb_free(&seg);
            }
        }
    }
}

void
coding_tui_render_priv_append_footer(sbuf_t*            frame,
                                     tui_app_t*         app,
                                     const tui_theme_t* th,
                                     bool               running,
                                     bool               ap_pending,
                                     bool               ui_pending,
                                     bool               expand,
                                     bool               show_tokens,
                                     int                rows,
                                     int                cols,
                                     int*               cur_row)
{
    if (*cur_row > rows) {
        return;
    }
    sb_printf(frame, "\x1b[%d;1H\x1b[2K", (*cur_row)++);
    size_t est_tok = coding_compact_estimate_history_tokens(app->history);
    size_t ctx_tok = coding_compact_effective_context_tokens(est_tok, app->last_prompt_tokens);
    long   ctx_win = (long)coding_compact_resolve_context_window_for_model(
        app->context_window, app->model);
    int    ctx_pct = (int)((ctx_tok * 100) / (size_t)ctx_win);
    if (ctx_pct > 100) {
        ctx_pct = 100;
    }
    char img_badge[32] = {0};
    if (app->pending_image_count > 0) {
        snprintf(img_badge, sizeof(img_badge), " [img:%u]", (unsigned)app->pending_image_count);
    }
    char footer[280];
    bool show_toast = false;
    if (app->toast_msg[0]) {
        if (tui_monotonic_ms() < app->toast_until_ms) {
            show_toast = !app->ctrl_c_warned && !ap_pending && !ui_pending;
        } else {
            app->toast_msg[0] = '\0';
        }
    }
    if (app->ctrl_c_warned) {
        snprintf(footer, sizeof(footer), " Press Ctrl+C again or Ctrl+D to exit");
    } else if (ap_pending) {
        snprintf(footer, sizeof(footer), " a/1: once  s/2: session  d/3: deny  f/4: feedback  p/5: always");
    } else if (ui_pending) {
        snprintf(footer, sizeof(footer), " ↑/↓ select  1-6 pick  Enter confirm  Esc cancel");
    } else if (show_toast) {
        snprintf(footer, sizeof(footer), "%s", app->toast_msg);
    } else if (!running && app->last_turn_failed) {
        snprintf(footer,
                 sizeof(footer),
                 " Model call failed — /retry or Alt+R to retry  |  Shift+Tab mode  Ctrl+O %s  ctx %d%%%s",
                 expand ? "collapse" : "expand",
                 ctx_pct,
                 img_badge);
    } else if (show_tokens && (app->session_total_tokens > 0 || app->session_tool_calls > 0)) {
        char cache_badge[32] = "";
        if (app->session_cached_tokens > 0 && app->session_prompt_tokens > 0) {
            int cpct = (int)(((long long)app->session_cached_tokens * 100LL) /
                             (long long)app->session_prompt_tokens);
            snprintf(cache_badge, sizeof(cache_badge), " · cache %d%%", cpct);
        }
        snprintf(footer,
                 sizeof(footer),
                 " Shift+Tab mode  Ctrl+O %s  Ctrl+C %s  | %d tools · %d tok%s · ctx %d%% · $%.4f%s",
                 expand ? "collapse" : "expand",
                 running ? "cancel" : "quit",
                 app->session_tool_calls,
                 app->session_total_tokens,
                 cache_badge,
                 ctx_pct,
                 app->session_cost,
                 img_badge);
    } else {
        snprintf(footer,
                 sizeof(footer),
                 " /help  Shift+Tab mode  @file  $skill  !cmd  Ctrl+O %s  Ctrl+D exit  | ctx %d%%%s",
                 expand ? "collapse" : "expand",
                 ctx_pct,
                 img_badge);
    }
    sb_append(frame,
              show_toast
                  ? th->success
                  : ((!running && !ap_pending && !ui_pending && !app->ctrl_c_warned && app->last_turn_failed)
                         ? th->warning
                         : ((ctx_pct >= 90) ? th->error : (ctx_pct >= 75 ? th->warning : th->muted))));
    sb_append_clipped(frame, footer, cols > 1 ? cols - 1 : 1);
    sb_append(frame, ANSI_RESET);
}

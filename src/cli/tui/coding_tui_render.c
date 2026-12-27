#include "cli/tui/coding_tui_render_priv.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

void
tui_render_frame(tui_app_t* app)
{
    /* Snapshot subagents before locking state_lock to preserve lock ordering */
    coding_subagent_info_t sa_infos[CODING_SUBAGENT_MAX_SLOTS];
    size_t                 sa_count = coding_subagent_list(sa_infos, CODING_SUBAGENT_MAX_SLOTS);

    pthread_mutex_lock(&app->state_lock);
    int                rows = app->rows > 0 ? (app->rows < 4 ? 4 : app->rows) : 24;
    int                cols = app->cols > 0 ? (app->cols < 16 ? 16 : app->cols) : 80;
    bool               running = app->turn_running;
    bool               shell_run = app->shell_mode;
    bool               web_run = app->web_mode;
    bool               ws_on = app->enable_web_search;
    bool               ap_pending = app->approval_pending;
    bool               ap_fb_mode = app->approval_feedback_mode;
    bool               ui_pending = app->user_input_pending && !ap_pending;
    bool               ui_custom = app->ui_custom_mode;
    time_t             turn_start = app->turn_start_sec;
    int                spin = app->spinner_idx;
    bool               show_think = app->show_thinking;
    bool               expand = app->expand_outputs;
    bool               show_git = app->status_show_git;
    bool               show_tokens = app->status_show_tokens;
    bool               show_effort = app->status_show_effort;
    const tui_theme_t* th = tui_theme_for_app(app);

    const char* mode_name = (app->sandbox == AI_SANDBOX_READ_ONLY)
                                ? "PLAN"
                                : (app->approval == AI_APPROVAL_NEVER ? "AUTO" : "EDIT");
    char header_left[512];
    char status_right[96];
    coding_tui_render_priv_build_header_strings(app,
                                                show_git,
                                                show_effort,
                                                ws_on,
                                                ap_pending,
                                                ui_pending,
                                                running,
                                                shell_run,
                                                web_run,
                                                turn_start,
                                                spin,
                                                mode_name,
                                                header_left,
                                                sizeof(header_left),
                                                status_right,
                                                sizeof(status_right));

    int          hint_indices[TUI_MAX_POPUP_ITEMS];
    int          hint_count = 0;
    popup_kind_t pkind = tui_update_popup(app, hint_indices, &hint_count);

    /* Build approval/modal/input overlay lines (strictly bounded to cols) */
    vlines_t ap_lines = {0};
    int      ap_fb_cursor_col = 1;
    tui_render_build_overlay_lines_locked(app, &ap_lines, cols, th, &ap_fb_cursor_col);

    /* Composer lines calculation */
    char        prompt_pfx[32];
    const char* comp_text = app->input.data ? app->input.data : "";
    size_t      comp_len = app->input.len;
    size_t      comp_cur = app->cursor <= app->input.len ? app->cursor : app->input.len;
    if (ap_pending && ap_fb_mode) {
        snprintf(prompt_pfx, sizeof(prompt_pfx), "feedback> ");
        comp_text = app->feedback_input.data ? app->feedback_input.data : "";
        comp_len = app->feedback_input.len;
        comp_cur = app->feedback_input.len;
    } else if (ap_pending) {
        snprintf(prompt_pfx, sizeof(prompt_pfx), "approval> ");
        comp_text = "";
        comp_len = 0;
        comp_cur = 0;
    } else if (ui_pending && ui_custom) {
        snprintf(prompt_pfx, sizeof(prompt_pfx), "answer> ");
        comp_text = app->ui_custom_input.data ? app->ui_custom_input.data : "";
        comp_len = app->ui_custom_input.len;
        comp_cur = app->ui_custom_input.len;
    } else if (ui_pending) {
        snprintf(prompt_pfx, sizeof(prompt_pfx), "select> ");
        comp_text = "";
        comp_len = 0;
        comp_cur = 0;
    } else {
        snprintf(prompt_pfx, sizeof(prompt_pfx), "[%s] pico> ", mode_name);
    }
    int pfx_w = (int)strlen(prompt_pfx);
    if (pfx_w > cols - 4) {
        pfx_w = cols > 4 ? cols - 4 : 0;
    }
    int comp_avail = cols - pfx_w - 1;
    if (comp_avail < 4) {
        comp_avail = 4;
    }
    coding_tui_render_comp_line_t clines[128];
    int                           cur_cline = 0;
    int                           cur_ccol = 0;
    int                           total_clines = coding_tui_render_priv_build_composer_lines(
        comp_text,
        comp_len,
        comp_cur,
        comp_avail,
        clines,
        128,
        &cur_cline,
        &cur_ccol);

    /* Strict exact row budget:
     * header_rows(2) + view_rows + ap_vis + hint_vis + comp_sep(1) + vis_clines + footer(1) == rows */
    int header_rows = rows >= 2 ? 2 : rows;
    int footer_rows = rows >= 3 ? 1 : 0;
    int comp_sep_rows = rows >= 4 ? 1 : 0;
    int avail_body = rows - header_rows - footer_rows - comp_sep_rows;
    if (avail_body < 0) {
        avail_body = 0;
    }

    int vis_clines = total_clines > TUI_MAX_COMPOSER_ROW ? TUI_MAX_COMPOSER_ROW : total_clines;
    if (vis_clines < 1) {
        vis_clines = 1;
    }
    if (avail_body <= 1) {
        vis_clines = avail_body;
    } else if (vis_clines > avail_body - 1) {
        vis_clines = avail_body - 1;
    }
    int comp_scroll = 0;
    if (vis_clines > 0) {
        if (cur_cline >= vis_clines) {
            comp_scroll = cur_cline - vis_clines + 1;
        }
        if (comp_scroll + vis_clines > total_clines) {
            comp_scroll = total_clines - vis_clines;
        }
        if (comp_scroll < 0) {
            comp_scroll = 0;
        }
    }

    int rem_for_view_and_overlays = avail_body - vis_clines;
    int status_vis = (running && !ap_pending && app->modal_kind == MODAL_NONE &&
                      rem_for_view_and_overlays >= 2)
                         ? 1
                         : 0;
    rem_for_view_and_overlays -= status_vis;
    int queued_vis = ((app->queued_prompt.len > 0 || app->steer_prompt.len > 0) && !ap_pending &&
                      !ui_pending && app->modal_kind == MODAL_NONE &&
                      rem_for_view_and_overlays >= 2)
                         ? 1
                         : 0;
    rem_for_view_and_overlays -= queued_vis;
    int min_view = rem_for_view_and_overlays >= 1 ? 1 : 0;
    int max_overlay = rem_for_view_and_overlays - min_view;
    int ap_vis = (int)ap_lines.count;
    if (ap_vis > max_overlay) {
        ap_vis = max_overlay;
    }
    int hint_vis = hint_count;
    if (ap_vis + hint_vis > max_overlay) {
        hint_vis = max_overlay - ap_vis;
        if (hint_vis < 0) {
            hint_vis = 0;
        }
    }

    /* Pinned Plan + Subagent dock above working status bar */
    vlines_t dock_lines = {0};
    bool     dock_shows_plan = false;
    bool     has_running_sa = false;
    int      dock_vis = 0;
    if (!ap_pending && !ui_pending && app->modal_kind == MODAL_NONE &&
        pkind == POPUP_NONE && ap_vis == 0 && hint_vis == 0) {
        int rem_vd = rem_for_view_and_overlays;
        int min_view_for_dock = (rem_vd >= 10) ? 6 : (rem_vd >= 5 ? 3 : 2);
        int max_dock = rem_vd - min_view_for_dock;
        int cap_dock = (rem_vd >= 16) ? 11 : (rem_vd / 2);
        if (max_dock > cap_dock) {
            max_dock = cap_dock;
        }
        if (max_dock < 0) {
            max_dock = 0;
        }
        tui_render_build_dock_lines_locked(app,
                                           sa_infos,
                                           sa_count,
                                           &dock_lines,
                                           cols,
                                           max_dock,
                                           spin,
                                           &dock_shows_plan,
                                           &has_running_sa);
        dock_vis = (int)dock_lines.count;
        if (dock_vis > max_dock) {
            dock_vis = max_dock;
        }
    } else {
        for (size_t si = 0; si < sa_count; si++) {
            if (sa_infos[si].status == CODING_SUBAGENT_RUNNING) {
                has_running_sa = true;
                break;
            }
        }
    }
    app->has_running_subagents = has_running_sa;
    if (!running && !has_running_sa) {
        app->turn_plan_active = false;
    }

    int view_rows = rem_for_view_and_overlays - ap_vis - hint_vis - dock_vis;
    if (view_rows < 0) {
        view_rows = 0;
    }

    /* Build transcript virtual lines */
    vlines_t vl = {0};
    tui_render_build_transcript_lines_locked(app, &vl, cols, show_think, expand);

    int total_lines = (int)vl.count;
    int max_scroll = total_lines > view_rows ? (total_lines - view_rows) : 0;
    if (app->scroll_target_entry >= 0 && (size_t)app->scroll_target_entry < app->entry_count) {
        int target_line = app->entries[app->scroll_target_entry].render_line_start;
        int desired_start = target_line > 2 ? target_line - 2 : 0;
        if (desired_start > max_scroll) {
            desired_start = max_scroll;
        }
        app->scroll_offset = max_scroll - desired_start;
        app->scroll_target_entry = -1;
    } else if ((app->scroll_offset > 0 || app->sel_dragging) && app->last_total_lines > 0 &&
               total_lines > app->last_total_lines) {
        app->scroll_offset += (total_lines - app->last_total_lines);
    }
    app->last_total_lines = total_lines;
    if (app->scroll_offset > max_scroll) {
        app->scroll_offset = max_scroll;
    }
    if (app->scroll_offset < 0) {
        app->scroll_offset = 0;
    }
    app->last_max_scroll = max_scroll;
    int start_line = max_scroll - app->scroll_offset;

    /* Snapshot transcript viewport geometry for mouse hit-testing */
    app->view_top_row = header_rows + 1;
    app->view_rows = view_rows;
    app->view_start_line = start_line;
    app->view_total_lines = total_lines;
    app->view_has_scroll_bar = (app->scroll_offset > 0 && view_rows > 0);

    /* Composer selections live in their own coordinate space (rendered by
     * tui_sel_comp_render_line); never highlight transcript lines for them. */
    bool has_sel = app->sel_active && !app->sel_in_composer;
    int  sel_l0 = 0, sel_c0 = 0, sel_l1 = 0, sel_c1 = 0;
    if (has_sel) {
        tui_sel_normalize(app->sel_anchor_line,
                          app->sel_anchor_col,
                          app->sel_end_line,
                          app->sel_end_col,
                          &sel_l0,
                          &sel_c0,
                          &sel_l1,
                          &sel_c1);
    }

    sbuf_t frame = {0};
    sb_append(&frame, ANSI_SYNC_BEGIN ANSI_HIDE_CURSOR ANSI_HOME);
    int cur_row = 1;

    coding_tui_render_priv_append_header_and_sep(&frame,
                                                 app,
                                                 th,
                                                 header_rows,
                                                 rows,
                                                 cols,
                                                 &cur_row,
                                                 header_left,
                                                 status_right,
                                                 ap_pending,
                                                 running);

    /* Transcript viewport rows */
    if (app->scroll_offset == 0) {
        app->find_status[0] = '\0';
    }
    for (int r = 0; r < view_rows && cur_row <= rows; r++) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        int idx = start_line + r;
        if (r == view_rows - 1 && app->scroll_offset > 0) {
            char scmsg[320];
            if (app->find_status[0]) {
                snprintf(scmsg,
                         sizeof(scmsg),
                         "  %s [scrolled ↑ %d/%d — End to follow]",
                         app->find_status,
                         app->scroll_offset,
                         max_scroll);
            } else {
                snprintf(scmsg,
                         sizeof(scmsg),
                         "  [scrolled ↑ %d/%d lines — Wheel/PgDn/End to follow]",
                         app->scroll_offset,
                         max_scroll);
            }
            sb_append(&frame, th->warning);
            sb_append_clipped(&frame, scmsg, cols);
            sb_append(&frame, ANSI_RESET);
        } else if (idx >= 0 && idx < total_lines) {
            const char* line_text = vl.items[idx].text ? vl.items[idx].text : "";
            if (has_sel && idx >= sel_l0 && idx <= sel_l1) {
                int c1_excl = (sel_c1 < INT_MAX) ? (sel_c1 + 1) : INT_MAX;
                int lc0 = 0;
                int lc1 = INT_MAX;
                if (sel_l0 == sel_l1) {
                    lc0 = sel_c0;
                    lc1 = c1_excl;
                } else if (idx == sel_l0) {
                    lc0 = sel_c0;
                    lc1 = INT_MAX;
                } else if (idx == sel_l1) {
                    lc0 = 0;
                    lc1 = c1_excl;
                }
                if (idx > 0 && vl.items[idx - 1].soft_wrapped &&
                    lc0 < (int)vl.items[idx].prefix_cols) {
                    lc0 = (int)vl.items[idx].prefix_cols;
                }
                tui_sel_append_highlighted_line(&frame, line_text, lc0, lc1);
            } else {
                sb_append(&frame, line_text);
            }
        }
    }

    /* Approval overlay rows (keep top header & bottom action/feedback bar visible when tight) */
    int ap_fb_row = -1;
    for (int i = 0; i < ap_vis && cur_row <= rows; i++) {
        size_t src_idx = (size_t)i;
        if (ap_vis < (int)ap_lines.count && i == ap_vis - 1) {
            src_idx = ap_lines.count - 1;
        }
        if (ap_fb_mode && src_idx == ap_lines.count - 1) {
            ap_fb_row = cur_row;
        }
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        sb_append(&frame, ap_lines.items[src_idx].text ? ap_lines.items[src_idx].text : "");
    }

    /* Autocomplete popup rows */
    coding_tui_render_priv_append_popup_rows(
        &frame, app, th, pkind, hint_indices, hint_vis, rows, cols, &cur_row);

    /* Pinned Plan + Subagent dock rows directly above working status bar */
    for (int i = 0; i < dock_vis && cur_row <= rows; i++) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        sb_append(&frame, dock_lines.items[i].text ? dock_lines.items[i].text : "");
    }

    coding_tui_render_priv_append_status_and_queued(
        &frame, app, th, status_vis, queued_vis, dock_shows_plan, turn_start, spin, rows, cols, &cur_row);

    int first_comp_row = 0;
    coding_tui_render_priv_append_composer(&frame,
                                           app,
                                           th,
                                           comp_sep_rows,
                                           vis_clines,
                                           comp_scroll,
                                           total_clines,
                                           clines,
                                           prompt_pfx,
                                           pfx_w,
                                           comp_text,
                                           comp_len,
                                           comp_avail,
                                           ap_pending,
                                           ui_pending,
                                           running,
                                           rows,
                                           cols,
                                           &cur_row,
                                           &first_comp_row);

    /* Footer (strictly clipped to cols - 1 so bottom-right cell never auto-scrolls) */
    if (footer_rows) {
        coding_tui_render_priv_append_footer(
            &frame, app, th, running, ap_pending, ui_pending, expand, show_tokens, rows, cols, &cur_row);
    }

    /* Position cursor inside composer or approval feedback box */
    int cursor_row = first_comp_row + (cur_cline - comp_scroll);
    int cursor_col = pfx_w + cur_ccol + 1;
    if (cursor_row < 1) {
        cursor_row = 1;
    }
    if (cursor_row > rows) {
        cursor_row = rows;
    }
    if (cursor_col > cols) {
        cursor_col = cols;
    }
    if (!ap_pending && vis_clines > 0) {
        sb_printf(&frame, "\x1b[%d;%dH%s", cursor_row, cursor_col, ANSI_SHOW_CURSOR);
    } else if (ap_fb_mode && ap_fb_row >= 1 && ap_fb_row <= rows) {
        sb_printf(&frame, "\x1b[%d;%dH%s", ap_fb_row, ap_fb_cursor_col, ANSI_SHOW_CURSOR);
    }
    sb_append(&frame, ANSI_SYNC_END);

    app->dirty = false;
    pthread_mutex_unlock(&app->state_lock);

    if (frame.data && frame.len > 0) {
        size_t off = 0;
        while (off < frame.len) {
            ssize_t w = write(STDOUT_FILENO, frame.data + off, frame.len - off);
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            off += (size_t)w;
        }
    }

    sb_free(&frame);
    vl_free(&vl);
    vl_free(&ap_lines);
    vl_free(&dock_lines);
}

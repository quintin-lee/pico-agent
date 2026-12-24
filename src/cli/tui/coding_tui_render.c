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

static const char*
tui_accent_color(const tui_app_t* app)
{
    if (!app) {
        return ANSI_CYAN;
    }
    if (strcmp(app->theme, "nord") == 0) {
        return ANSI_BLUE;
    }
    if (strcmp(app->theme, "mono") == 0) {
        return ANSI_BOLD;
    }
    return ANSI_CYAN;
}

typedef struct {
    size_t start;
    size_t end;
} comp_line_t;

static int
build_composer_lines(const char*  buf,
                     size_t       blen,
                     size_t       cur,
                     int          avail,
                     comp_line_t* lines,
                     int          max_lines,
                     int*         out_cur_line,
                     int*         out_cur_col)
{
    int count = 0;
    int cur_line = 0;
    int cur_col = 0;
    if (avail < 4) {
        avail = 4;
    }
    if (!buf || blen == 0) {
        lines[0] = (comp_line_t){0, 0};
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
        lines[count++] = (comp_line_t){lstart, pos};
        if (pos >= blen) {
            break;
        }
        if (buf[pos] == '\n') {
            pos++;
            if (pos == blen && count < max_lines) {
                lines[count] = (comp_line_t){blen, blen};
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
        lines[0] = (comp_line_t){0, 0};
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
tui_render_frame(tui_app_t* app)
{
    static const char* const k_spin[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

    /* Snapshot subagents before locking state_lock to preserve lock ordering */
    coding_subagent_info_t sa_infos[CODING_SUBAGENT_MAX_SLOTS];
    size_t                 sa_count = coding_subagent_list(sa_infos, CODING_SUBAGENT_MAX_SLOTS);

    pthread_mutex_lock(&app->state_lock);
    int                   rows = app->rows > 0 ? (app->rows < 4 ? 4 : app->rows) : 24;
    int                   cols = app->cols > 0 ? (app->cols < 16 ? 16 : app->cols) : 80;
    bool                  running = app->turn_running;
    bool                  shell_run = app->shell_mode;
    bool                  web_run = app->web_mode;
    bool                  ws_on = app->enable_web_search;
    bool                  ap_pending = app->approval_pending;
    bool                  ap_fb_mode = app->approval_feedback_mode;
    bool                  ui_pending = app->user_input_pending && !ap_pending;
    bool                  ui_custom = app->ui_custom_mode;
    time_t                turn_start = app->turn_start_sec;
    int                   spin = app->spinner_idx;
    bool                  show_think = app->show_thinking;
    bool                  expand = app->expand_outputs;
    bool                  show_git = app->status_show_git;
    bool                  show_tokens = app->status_show_tokens;
    bool                  show_effort = app->status_show_effort;
    const char*           accent = tui_accent_color(app);

    const char* mode_name = (app->sandbox == AI_SANDBOX_READ_ONLY)
                                ? "PLAN"
                                : (app->approval == AI_APPROVAL_NEVER ? "AUTO" : "EDIT");
    const char* ws_base = strrchr(app->workspace_root, '/');
    const char* ws_disp = (ws_base && ws_base[1]) ? (ws_base + 1) : app->workspace_root;
    char        dirty_buf[24] = {0};
    if (show_git && app->git_dirty_count > 0) {
        snprintf(dirty_buf, sizeof(dirty_buf), "*%d", app->git_dirty_count);
    }
    char effort_hdr[48] = {0};
    if (show_effort) {
        bool has_eff = app->reasoning_effort[0] && strcmp(app->reasoning_effort, "auto") != 0;
        bool has_tier = app->service_tier[0] && strcmp(app->service_tier, "auto") != 0 &&
                        strcmp(app->service_tier, "default") != 0;
        if (has_eff && has_tier) {
            snprintf(effort_hdr, sizeof(effort_hdr), "(%.10s·%.10s)", app->reasoning_effort, app->service_tier);
        } else if (has_eff) {
            snprintf(effort_hdr, sizeof(effort_hdr), "(%.10s)", app->reasoning_effort);
        } else if (has_tier) {
            snprintf(effort_hdr, sizeof(effort_hdr), "(%.10s)", app->service_tier);
        }
    }
    char web_badge[24] = {0};
    if (ws_on) {
        const char* wmode = ai_web_search_get_mode();
        snprintf(web_badge,
                 sizeof(web_badge),
                 "%s",
                 (wmode && strcmp(wmode, "cached") == 0) ? "[web:cached]" : "[web]");
    }
    char header_left[512];
    snprintf(header_left,
             sizeof(header_left),
             " pico-agent TUI %.24s%s%.14s%s [%s][%s]%s%s%.20s%s",
             ws_disp,
             (show_git && app->git_branch[0]) ? " git:" : "",
             (show_git && app->git_branch[0]) ? app->git_branch : "",
             dirty_buf,
             ai_sandbox_mode_to_string(app->sandbox),
             ai_approval_policy_to_string(app->approval),
             web_badge,
             app->model[0] ? " " : "",
             app->model[0] ? app->model : "",
             effort_hdr);

    char status_right[96];
    if (ap_pending) {
        snprintf(status_right, sizeof(status_right), " ⚠ APPROVAL ");
    } else if (ui_pending) {
        snprintf(status_right, sizeof(status_right), " ? INPUT ");
    } else if (running) {
        long elapsed = (long)(time(NULL) - turn_start);
        if (elapsed < 0) {
            elapsed = 0;
        }
        snprintf(status_right,
                 sizeof(status_right),
                 " %s %s %lds ",
                 k_spin[spin % 10],
                 shell_run ? "sh" : (web_run ? "web" : "run"),
                 elapsed);
    } else {
        snprintf(status_right, sizeof(status_right), " ● %s ", mode_name);
    }

    int          hint_indices[TUI_MAX_POPUP_ITEMS];
    int          hint_count = 0;
    popup_kind_t pkind = tui_update_popup(app, hint_indices, &hint_count);

    /* Build approval overlay lines (strictly bounded to cols) */
    /* Build approval/modal/input overlay lines (strictly bounded to cols) */
    vlines_t ap_lines = {0};
    int      ap_fb_cursor_col = 1;
    tui_render_build_overlay_lines_locked(app, &ap_lines, cols, accent, &ap_fb_cursor_col);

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
    comp_line_t clines[128];
    int         cur_cline = 0;
    int         cur_ccol = 0;
    int         total_clines = build_composer_lines(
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

    bool has_sel = app->sel_active;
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

    /* Row 1: Header bar (clear-first row positioning prevents xenl last-column erasure) */
    if (header_rows >= 1 && cur_row <= rows) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        sb_append(&frame, ANSI_BG_HEADER ANSI_BOLD ANSI_WHITE);
        int right_w = utf8_display_width(status_right, strlen(status_right));
        if (right_w > cols) {
            right_w = cols;
        }
        int max_left = cols - right_w;
        int printed_w = (max_left > 0) ? sb_append_clipped(&frame, header_left, max_left) : 0;
        for (int pad = printed_w; pad < cols - right_w; pad++) {
            sb_append_n(&frame, " ", 1);
        }
        if (ap_pending) {
            sb_append(&frame, ANSI_YELLOW);
        } else if (running) {
            sb_append(&frame, ANSI_CYAN);
        } else if (app->sandbox == AI_SANDBOX_READ_ONLY) {
            sb_append(&frame, ANSI_BLUE);
        } else if (app->approval == AI_APPROVAL_NEVER) {
            sb_append(&frame, ANSI_MAGENTA);
        } else {
            sb_append(&frame, ANSI_GREEN);
        }
        if (right_w > 0) {
            sb_append_clipped(&frame, status_right, right_w);
        }
        sb_append(&frame, ANSI_RESET);
    }

    /* Row 2: Separator */
    if (header_rows >= 2 && cur_row <= rows) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        sb_append(&frame, ANSI_DIM);
        for (int i = 0; i < cols; i++) {
            sb_append(&frame, "─");
        }
        sb_append(&frame, ANSI_RESET);
    }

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
            sb_append(&frame, ANSI_YELLOW);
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
    for (int i = 0; i < hint_vis && cur_row <= rows; i++) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        bool selected = (i == app->popup_sel);
        if (pkind == POPUP_SLASH) {
            const slash_cmd_t* sc = &k_slash_cmds[hint_indices[i]];
            char               row_plain[256];
            snprintf(row_plain, sizeof(row_plain), "  %-12s %s", sc->cmd, sc->desc);
            sb_append(&frame, selected ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_BG_HINT ANSI_CYAN);
            sb_append_clipped(&frame, row_plain, cols);
            sb_append(&frame, ANSI_RESET);
        } else if (pkind == POPUP_AT_FILE && i < app->at_cache_count) {
            char row_plain[512];
            snprintf(row_plain, sizeof(row_plain), "  @%s", app->at_cache_items[i]);
            sb_append(&frame, selected ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_BG_HINT ANSI_CYAN);
            sb_append_clipped(&frame, row_plain, cols);
            sb_append(&frame, ANSI_RESET);
        } else if (pkind == POPUP_SKILL && i < app->skill_cache_count) {
            char row_plain[320];
            snprintf(row_plain, sizeof(row_plain), "  $%-16s %s", app->skill_cache_names[i], app->skill_cache_descs[i]);
            sb_append(&frame, selected ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_BG_HINT ANSI_CYAN);
            sb_append_clipped(&frame, row_plain, cols);
            sb_append(&frame, ANSI_RESET);
        } else if (pkind == POPUP_PROMPT && i < app->skill_cache_count) {
            char row_plain[320];
            snprintf(row_plain, sizeof(row_plain), "  /prompts:%-14s %s", app->skill_cache_names[i], app->skill_cache_descs[i]);
            sb_append(&frame, selected ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_BG_HINT ANSI_CYAN);
            sb_append_clipped(&frame, row_plain, cols);
            sb_append(&frame, ANSI_RESET);
        }
    }

    /* Pinned Plan + Subagent dock rows directly above working status bar */
    for (int i = 0; i < dock_vis && cur_row <= rows; i++) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        sb_append(&frame, dock_lines.items[i].text ? dock_lines.items[i].text : "");
    }

    /* Live working status row above composer */
    if (status_vis && cur_row <= rows) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        long elapsed = (long)(time(NULL) - turn_start);
        if (elapsed < 0) {
            elapsed = 0;
        }
        char sline[320];
        if (!dock_shows_plan && app->active_plan_summary[0]) {
            snprintf(sline,
                     sizeof(sline),
                     "  %s %s · %.96s (%lds · esc to interrupt)",
                     k_spin[spin % 10],
                     app->active_status_text[0] ? app->active_status_text : "Working",
                     app->active_plan_summary,
                     elapsed);
        } else {
            snprintf(sline,
                     sizeof(sline),
                     "  %s %s (%lds · esc to interrupt)",
                     k_spin[spin % 10],
                     app->active_status_text[0] ? app->active_status_text : "Working",
                     elapsed);
        }
        sb_append(&frame, ANSI_CYAN);
        sb_append_clipped(&frame, sline, cols);
        sb_append(&frame, ANSI_RESET);
    }

    /* Queued follow-up / steer prompt banner */
    if (queued_vis && cur_row <= rows) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        sbuf_t qsan = {0};
        char   qline[320];
        if (app->steer_prompt.len > 0) {
            tui_sanitize_plain(app->steer_prompt.data ? app->steer_prompt.data : "",
                               app->steer_prompt.len,
                               &qsan,
                               false);
            snprintf(qline,
                     sizeof(qline),
                     "  ⚡ Steer queued: %.180s (applies at next tool boundary)",
                     qsan.data ? qsan.data : "");
        } else {
            tui_sanitize_plain(app->queued_prompt.data ? app->queued_prompt.data : "",
                               app->queued_prompt.len,
                               &qsan,
                               false);
            snprintf(qline,
                     sizeof(qline),
                     "  ↳ Queued: %.180s (Alt+↑ edit · Esc clear)",
                     qsan.data ? qsan.data : "");
        }
        sb_free(&qsan);
        sb_append(&frame, ANSI_YELLOW);
        sb_append_clipped(&frame, qline, cols);
        sb_append(&frame, ANSI_RESET);
    }

    /* Composer separator */
    if (comp_sep_rows && cur_row <= rows) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        sb_append(&frame, ANSI_DIM);
        for (int i = 0; i < cols; i++) {
            sb_append(&frame, "─");
        }
        sb_append(&frame, ANSI_RESET);
    }

    /* Composer prompt lines (tabs expanded identically to build_composer_lines) */
    int         first_comp_row = cur_row;
    const char* inp_buf = comp_text;
    for (int r = 0; r < vis_clines && cur_row <= rows; r++) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        int         li = comp_scroll + r;
        const char* pcolor = (ap_pending || ui_pending)
                                 ? ANSI_YELLOW
                                 : (app->sandbox == AI_SANDBOX_READ_ONLY
                                        ? ANSI_BLUE
                                        : (app->approval == AI_APPROVAL_NEVER ? ANSI_MAGENTA : accent));
        if (r == 0) {
            sb_printf(&frame, ANSI_BOLD "%s", pcolor);
            sb_append_clipped(&frame, prompt_pfx, pfx_w);
            sb_append(&frame, ANSI_RESET);
        } else {
            for (int sp = 0; sp < pfx_w; sp++) {
                sb_append_n(&frame, " ", 1);
            }
        }
        if (li >= 0 && li < total_clines) {
            if (r == 0 && total_clines == 1 && comp_len == 0 && !ap_pending && !ui_pending && !running) {
                sb_append(&frame, ANSI_DIM);
                sb_append_clipped(&frame, "Ask anything · @file · $skill · !cmd · /help", comp_avail);
                sb_append(&frame, ANSI_RESET);
            } else {
                sbuf_t seg = {0};
                tui_sanitize_plain(inp_buf + clines[li].start,
                                   clines[li].end - clines[li].start,
                                   &seg,
                                   false);
                if (seg.data) {
                    sb_append_clipped(&frame, seg.data, comp_avail);
                }
                sb_free(&seg);
            }
        }
    }

    /* Footer (strictly clipped to cols - 1 so bottom-right cell never auto-scrolls) */
    if (footer_rows && cur_row <= rows) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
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
        sb_append(&frame,
                  show_toast
                      ? ANSI_GREEN
                      : ((!running && !ap_pending && !ui_pending && !app->ctrl_c_warned && app->last_turn_failed)
                             ? ANSI_YELLOW
                             : ((ctx_pct >= 90) ? ANSI_RED : (ctx_pct >= 75 ? ANSI_YELLOW : ANSI_DIM))));
        sb_append_clipped(&frame, footer, cols > 1 ? cols - 1 : 1);
        sb_append(&frame, ANSI_RESET);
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

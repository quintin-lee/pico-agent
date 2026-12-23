#include "cli/coding_tui_priv.h"
#include "cli/coding_config.h"
#include "application/ai/config_provider.h"
#include "services/ai/coding/coding_bg_proc.h"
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

    pthread_mutex_lock(&app->state_lock);
    int                   rows = app->rows > 0 ? (app->rows < 4 ? 4 : app->rows) : 24;
    int                   cols = app->cols > 0 ? (app->cols < 16 ? 16 : app->cols) : 80;
    bool                  running = app->turn_running;
    bool                  shell_run = app->shell_mode;
    bool                  ap_pending = app->approval_pending;
    bool                  ap_fb_mode = app->approval_feedback_mode;
    int                   ap_btn = app->approval_btn_idx;
    ai_approval_request_t ap_req = app->approval_req;
    bool                  ui_pending = app->user_input_pending && !ap_pending;
    int                   ui_q_idx = app->ui_q_idx;
    int                   ui_q_cnt = app->ui_q_count;
    int                   ui_opt_sel = app->ui_opt_sel;
    bool                  ui_custom = app->ui_custom_mode;
    tui_ui_question_t     ui_q = (ui_pending && ui_q_idx >= 0 && ui_q_idx < 3)
                                     ? app->ui_questions[ui_q_idx]
                                     : (tui_ui_question_t){0};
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
    char effort_hdr[32] = {0};
    if (show_effort && app->reasoning_effort[0] && strcmp(app->reasoning_effort, "auto") != 0) {
        snprintf(effort_hdr, sizeof(effort_hdr), "(%.10s)", app->reasoning_effort);
    }
    char header_left[512];
    snprintf(header_left,
             sizeof(header_left),
             " pico-agent TUI %.24s%s%.14s%s [%s][%s]%s%.20s%s",
             ws_disp,
             (show_git && app->git_branch[0]) ? " git:" : "",
             (show_git && app->git_branch[0]) ? app->git_branch : "",
             dirty_buf,
             ai_sandbox_mode_to_string(app->sandbox),
             ai_approval_policy_to_string(app->approval),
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
                 shell_run ? "sh" : "run",
                 elapsed);
    } else {
        snprintf(status_right, sizeof(status_right), " ● %s ", mode_name);
    }

    int          hint_indices[TUI_MAX_POPUP_ITEMS];
    int          hint_count = 0;
    popup_kind_t pkind = tui_update_popup(app, hint_indices, &hint_count);

    /* Build approval overlay lines (strictly bounded to cols) */
    vlines_t ap_lines = {0};
    int      ap_fb_cursor_col = 1;
    if (ap_pending) {
        sbuf_t top_hdr = {0};
        sb_append(&top_hdr, "╭─ Approval Required ");
        int hw = utf8_display_width(top_hdr.data, top_hdr.len);
        for (int k = hw; k < cols - 1; k++) {
            sb_append(&top_hdr, "─");
        }
        sb_append(&top_hdr, "╮");
        vl_push_wrapped(&ap_lines, "", ANSI_BOLD ANSI_YELLOW, top_hdr.data ? top_hdr.data : "╭─ Approval╮", cols);
        sb_free(&top_hdr);
        char s1[384];
        snprintf(s1, sizeof(s1), "Tool: %s  Reason: %s", ap_req.tool_name, ap_req.reason);
        vl_push_wrapped(&ap_lines, "│ ", ANSI_YELLOW, s1, cols);
        if (ap_req.command[0]) {
            char sc[1100];
            snprintf(sc, sizeof(sc), "Command: %s", ap_req.command);
            vl_push_wrapped(&ap_lines, "│ ", ANSI_BOLD ANSI_WHITE, sc, cols);
        }
        if (ap_req.path[0]) {
            char sp[1100];
            snprintf(sp, sizeof(sp), "Path: %s", ap_req.path);
            vl_push_wrapped(&ap_lines, "│ ", ANSI_CYAN, sp, cols);
        }
        if (ap_req.diff_preview[0]) {
            const char* dp = ap_req.diff_preview;
            int         shown = 0;
            while (*dp && shown < 6) {
                const char* nl = strchr(dp, '\n');
                size_t      dl = nl ? (size_t)(nl - dp) : strlen(dp);
                char*       dline = (char*)malloc(dl + 1);
                if (!dline) {
                    break;
                }
                memcpy(dline, dp, dl);
                dline[dl] = '\0';
                const char* ds = dline[0] == '+' ? ANSI_GREEN : (dline[0] == '-' ? ANSI_RED : ANSI_DIM);
                vl_push_wrapped(&ap_lines, "│ ", ds, dline, cols);
                free(dline);
                shown++;
                if (!nl) {
                    break;
                }
                dp = nl + 1;
            }
        }
        if (ap_fb_mode) {
            const char* fbpfx = "│ Feedback (Enter send, Esc back): ";
            const char* fbtxt = app->feedback_input.data ? app->feedback_input.data : "";
            sbuf_t      fb_line = {0};
            sb_append(&fb_line, ANSI_BOLD ANSI_RED);
            int pcols = sb_append_clipped(&fb_line, fbpfx, cols);
            int tcols = sb_append_clipped(&fb_line, fbtxt, cols - pcols > 0 ? cols - pcols : 0);
            sb_append(&fb_line, ANSI_RESET);
            ap_fb_cursor_col = pcols + tcols + 1;
            if (ap_fb_cursor_col > cols) {
                ap_fb_cursor_col = cols;
            }
            vl_push_owned(&ap_lines, fb_line.data ? fb_line.data : strdup(""));
        } else {
            static const char* const k_btns[5] = {
                " [a] Allow once ",
                " [s] Session ",
                " [d] Deny ",
                " [f] Feedback ",
                " [p] Always ",
            };
            sbuf_t bar = {0};
            int    used = 0;
            for (int b = 0; b < 5; b++) {
                int bw = (int)strlen(k_btns[b]);
                if (b > 0 && used + 1 + bw > cols) {
                    break;
                }
                if (b > 0) {
                    sb_append_n(&bar, " ", 1);
                    used += 1;
                }
                if (ap_btn == b) {
                    sb_append(&bar, ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE);
                } else {
                    sb_append(&bar, ANSI_DIM);
                }
                int w = sb_append_clipped(&bar, k_btns[b], cols - used);
                sb_append(&bar, ANSI_RESET);
                used += w;
            }
            vl_push_owned(&ap_lines, bar.data ? bar.data : strdup(""));
        }
    } else if (app->modal_kind != MODAL_NONE) {
        int fidx[256];
        int fcnt = tui_modal_filtered_indices(app, fidx, 256);
        if (app->modal_sel >= fcnt) {
            app->modal_sel = fcnt > 0 ? fcnt - 1 : 0;
        }
        if (app->modal_sel < 0) {
            app->modal_sel = 0;
        }
        int max_vis = 8;
        if (app->modal_sel < app->modal_scroll) {
            app->modal_scroll = app->modal_sel;
        }
        if (app->modal_sel >= app->modal_scroll + max_vis) {
            app->modal_scroll = app->modal_sel - max_vis + 1;
        }
        if (app->modal_scroll < 0) {
            app->modal_scroll = 0;
        }

        sbuf_t top_hdr = {0};
        sb_printf(&top_hdr, "╭─ %s ", app->modal_title);
        int hw = utf8_display_width(top_hdr.data, top_hdr.len);
        for (int k = hw; k < cols - 1; k++) {
            sb_append(&top_hdr, "─");
        }
        sb_append(&top_hdr, "╮");
        vl_push_wrapped(&ap_lines, "", ANSI_BOLD ANSI_CYAN, top_hdr.data ? top_hdr.data : "╭─ Select╮", cols);
        sb_free(&top_hdr);

        if (app->modal_filterable) {
            sbuf_t fl = {0};
            sb_printf(&fl, "Filter: %s", app->modal_filter.data ? app->modal_filter.data : "");
            vl_push_wrapped(&ap_lines, "│ ", ANSI_WHITE, fl.data ? fl.data : "Filter:", cols);
            sb_free(&fl);
        }

        if (fcnt == 0) {
            vl_push_wrapped(&ap_lines, "│ ", ANSI_DIM, "(no matching items)", cols);
        } else {
            int end = app->modal_scroll + max_vis;
            if (end > fcnt) {
                end = fcnt;
            }
            for (int k = app->modal_scroll; k < end; k++) {
                const tui_modal_item_t* it = &app->modal_items[fidx[k]];
                bool                    selected = (k == app->modal_sel);
                sbuf_t                  row = {0};
                char                    prefix[8];
                snprintf(prefix, sizeof(prefix), "%s%s ", selected ? "›" : " ", it->active ? "*" : " ");
                sb_append(&row, selected ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_WHITE);
                sb_append(&row, "│ ");
                int w = sb_append_clipped(&row, prefix, cols - 2);
                w += sb_append_clipped(&row, it->label, cols - 2 - w > 0 ? cols - 2 - w : 0);
                if (it->desc[0] && w + 3 < cols - 2) {
                    if (!selected) {
                        sb_append(&row, ANSI_DIM);
                    }
                    w += sb_append_clipped(&row, "  ", cols - 2 - w);
                    w += sb_append_clipped(&row, it->desc, cols - 2 - w);
                }
                sb_append(&row, ANSI_RESET);
                vl_push_owned(&ap_lines, row.data ? row.data : strdup(""));
            }
        }

        sbuf_t bot = {0};
        sb_append(&bot, "╰─ ↑/↓ select · Enter confirm · Esc cancel ");
        int bw = utf8_display_width(bot.data, bot.len);
        for (int k = bw; k < cols - 1; k++) {
            sb_append(&bot, "─");
        }
        sb_append(&bot, "╯");
        vl_push_wrapped(&ap_lines, "", ANSI_DIM ANSI_CYAN, bot.data ? bot.data : "╰──╯", cols);
        sb_free(&bot);
    } else if (ui_pending) {
        sbuf_t top_hdr = {0};
        sb_printf(&top_hdr, "╭─ Question %d/%d: %.48s ", ui_q_idx + 1, ui_q_cnt > 0 ? ui_q_cnt : 1, ui_q.header);
        int hw = utf8_display_width(top_hdr.data, top_hdr.len);
        for (int k = hw; k < cols - 1; k++) {
            sb_append(&top_hdr, "─");
        }
        sb_append(&top_hdr, "╮");
        vl_push_wrapped(&ap_lines, "", accent, top_hdr.data ? top_hdr.data : "╭─ Question╮", cols);
        sb_free(&top_hdr);
        vl_push_wrapped(&ap_lines, "│ ", ANSI_BOLD ANSI_WHITE, ui_q.question, cols);
        for (int oi = 0; oi < ui_q.opt_count; oi++) {
            bool   sel = (!ui_custom && oi == ui_opt_sel);
            sbuf_t row = {0};
            sb_append(&row, sel ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_WHITE);
            sb_printf(&row, "│ %s [%d] %s", sel ? "▸" : " ", oi + 1, ui_q.opt_labels[oi]);
            if (ui_q.opt_descs[oi][0]) {
                sb_printf(&row, " — %s", ui_q.opt_descs[oi]);
            }
            sb_append(&row, ANSI_RESET);
            vl_push_owned(&ap_lines, row.data ? row.data : strdup(""));
        }
        {
            bool   sel = (ui_custom || ui_opt_sel == ui_q.opt_count);
            sbuf_t row = {0};
            sb_append(&row, sel ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_DIM);
            sb_printf(&row, "│ %s [Other] Type a custom answer", sel ? "▸" : " ");
            sb_append(&row, ANSI_RESET);
            vl_push_owned(&ap_lines, row.data ? row.data : strdup(""));
        }
        sbuf_t bot = {0};
        sb_append(&bot, ui_custom ? "╰─ Type answer · Enter submit · Esc back " : "╰─ ↑/↓ or 1-6 select · Enter confirm · Esc cancel ");
        int bw = utf8_display_width(bot.data, bot.len);
        for (int k = bw; k < cols - 1; k++) {
            sb_append(&bot, "─");
        }
        sb_append(&bot, "╯");
        vl_push_wrapped(&ap_lines, "", ANSI_DIM, bot.data ? bot.data : "╰──╯", cols);
        sb_free(&bot);
    }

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
    int view_rows = rem_for_view_and_overlays - ap_vis - hint_vis;
    if (view_rows < 0) {
        view_rows = 0;
    }

    /* Build transcript virtual lines */
    vlines_t vl = {0};
    for (size_t i = 0; i < app->entry_count; i++) {
        tui_entry_t* e = &app->entries[i];
        e->render_line_start = (int)vl.count;
        if (!expand && tui_is_exploration_tool_entry(e)) {
            size_t j = i + 1;
            while (j < app->entry_count && tui_is_exploration_tool_entry(&app->entries[j])) {
                app->entries[j].render_line_start = (int)vl.count;
                j++;
            }
            if (j - i >= 2) {
                size_t  reads = 0;
                size_t  lists = 0;
                size_t  searches = 0;
                int64_t total_ms = 0;
                for (size_t k = i; k < j; k++) {
                    const tui_entry_t* ke = &app->entries[k];
                    if (strcmp(ke->title, "read_file") == 0) {
                        reads++;
                    } else if (strcmp(ke->title, "list_dir") == 0) {
                        lists++;
                    } else {
                        searches++;
                    }
                    if (ke->elapsed_ms > 0) {
                        total_ms += ke->elapsed_ms;
                    }
                }
                char   sum[256];
                size_t pos = 0;
                pos += (size_t)snprintf(sum + pos, sizeof(sum) - pos, "✓ Explored ");
                bool need_comma = false;
                if (reads > 0 && pos < sizeof(sum)) {
                    pos += (size_t)snprintf(
                        sum + pos, sizeof(sum) - pos, "%zu %s", reads, reads == 1 ? "read" : "reads");
                    need_comma = true;
                }
                if (lists > 0 && pos < sizeof(sum)) {
                    pos += (size_t)snprintf(sum + pos,
                                            sizeof(sum) - pos,
                                            "%s%zu %s",
                                            need_comma ? ", " : "",
                                            lists,
                                            lists == 1 ? "list" : "lists");
                    need_comma = true;
                }
                if (searches > 0 && pos < sizeof(sum)) {
                    pos += (size_t)snprintf(sum + pos,
                                            sizeof(sum) - pos,
                                            "%s%zu %s",
                                            need_comma ? ", " : "",
                                            searches,
                                            searches == 1 ? "search" : "searches");
                }
                if (total_ms > 0 && pos < sizeof(sum)) {
                    if (total_ms < 1000) {
                        pos += (size_t)snprintf(
                            sum + pos, sizeof(sum) - pos, " (%lldms)", (long long)total_ms);
                    } else {
                        pos += (size_t)snprintf(
                            sum + pos, sizeof(sum) - pos, " (%.1fs)", (double)total_ms / 1000.0);
                    }
                }
                if (pos < sizeof(sum)) {
                    snprintf(sum + pos, sizeof(sum) - pos, " — Ctrl+O expand");
                }
                vl_push_wrapped(&vl, "  ", ANSI_DIM, sum, cols);
                i = j - 1;
                continue;
            }
        }
        switch (e->kind) {
        case ENTRY_BANNER:
            tui_render_banner_card(&vl, app, cols);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_USER:
            vl_push_wrapped(&vl, "› ", ANSI_BOLD ANSI_CYAN, e->text.data ? e->text.data : "", cols);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_ASSISTANT:
            tui_render_assistant_markdown(&vl, e->text.data ? e->text.data : "", cols);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_THINKING:
            if (show_think && e->text.data && e->text.len > 0) {
                vl_push_wrapped(&vl, "  · thinking: ", ANSI_DIM, e->text.data, cols);
            }
            break;
        case ENTRY_TOOL: {
            char dur[32] = {0};
            if (e->done && e->elapsed_ms >= 0) {
                if (e->elapsed_ms < 1000) {
                    snprintf(dur, sizeof(dur), " (%lldms)", (long long)e->elapsed_ms);
                } else {
                    snprintf(dur, sizeof(dur), " (%.1fs)", (double)e->elapsed_ms / 1000.0);
                }
            }
            char head[800];
            snprintf(head,
                     sizeof(head),
                     "%s %s %s%s",
                     e->done ? (e->is_err ? "✗" : "✓") : "⟳",
                     e->title,
                     e->args,
                     dur);
            vl_push_wrapped(&vl,
                            "  ",
                            e->is_err ? ANSI_RED : (e->done ? ANSI_GREEN : ANSI_YELLOW),
                            head,
                            cols);
            if (e->output.data && e->output.len > 0 && (expand || e->is_err || !e->done)) {
                const char* op = e->output.data;
                size_t      olen = e->output.len;
                int         max_tail = expand ? 100000 : (e->is_err ? 8 : 4);
                int         nl_seen = 0;
                size_t      tail_start = olen;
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
                    vl_push_wrapped(&vl, "    │ ", ANSI_DIM, "... (earlier output hidden — Ctrl+O expand)", cols);
                }
                vl_push_wrapped(&vl, "    │ ", ANSI_DIM, op + tail_start, cols);
            }
            if (e->done && e->text.data && e->text.len > 0 && (expand || e->is_err)) {
                vl_push_wrapped(&vl, "    → ", e->is_err ? ANSI_RED : ANSI_DIM, e->text.data, cols);
            }
            break;
        }
        case ENTRY_DIFF:
            tui_render_diff_lines(&vl, e->title, e->text.data ? e->text.data : "", cols, expand);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_PLAN:
            tui_render_plan_lines(&vl, e->text.data ? e->text.data : "", cols);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_COMPACT: {
            char hdr[220];
            snprintf(hdr,
                     sizeof(hdr),
                     "──── ✦ %s ────",
                     e->title[0] ? e->title : "Context compacted");
            vl_push_wrapped(&vl, "  ", ANSI_CYAN, hdr, cols);
            if (expand && e->text.data && e->text.len > 0) {
                vl_push_wrapped(&vl, "  │ ", ANSI_DIM, e->text.data, cols);
            }
            vl_push_owned(&vl, strdup(""));
            break;
        }
        case ENTRY_ERROR:
            vl_push_wrapped(&vl, "✗ ", ANSI_BOLD ANSI_RED, e->text.data ? e->text.data : "", cols);
            vl_push_owned(&vl, strdup(""));
            break;
        case ENTRY_SYSTEM:
        default:
            vl_push_wrapped(&vl, "  ", ANSI_DIM, e->text.data ? e->text.data : "", cols);
            break;
        }
    }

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
    } else if (app->scroll_offset > 0 && app->last_total_lines > 0 && total_lines > app->last_total_lines) {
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
            sb_append(&frame, vl.items[idx].text ? vl.items[idx].text : "");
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

    /* Live working status row above composer */
    if (status_vis && cur_row <= rows) {
        sb_printf(&frame, "\x1b[%d;1H\x1b[2K", cur_row++);
        long elapsed = (long)(time(NULL) - turn_start);
        if (elapsed < 0) {
            elapsed = 0;
        }
        char sline[320];
        if (app->active_plan_summary[0]) {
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
        if (app->ctrl_c_warned) {
            snprintf(footer, sizeof(footer), " Press Ctrl+C again or Ctrl+D to exit");
        } else if (ap_pending) {
            snprintf(footer, sizeof(footer), " a/1: once  s/2: session  d/3: deny  f/4: feedback  p/5: always");
        } else if (ui_pending) {
            snprintf(footer, sizeof(footer), " ↑/↓ select  1-6 pick  Enter confirm  Esc cancel");
        } else if (!running && app->last_turn_failed) {
            snprintf(footer,
                     sizeof(footer),
                     " Model call failed — /retry or Alt+R to retry  |  Shift+Tab mode  Ctrl+O %s  ctx %d%%%s",
                     expand ? "collapse" : "expand",
                     ctx_pct,
                     img_badge);
        } else if (show_tokens && (app->session_total_tokens > 0 || app->session_tool_calls > 0)) {
            snprintf(footer,
                     sizeof(footer),
                     " Shift+Tab mode  Ctrl+O %s  Ctrl+C %s  | %d tools · %d tok · ctx %d%% · $%.4f%s",
                     expand ? "collapse" : "expand",
                     running ? "cancel" : "quit",
                     app->session_tool_calls,
                     app->session_total_tokens,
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
                  (!running && !ap_pending && !ui_pending && !app->ctrl_c_warned && app->last_turn_failed)
                      ? ANSI_YELLOW
                      : ((ctx_pct >= 90) ? ANSI_RED : (ctx_pct >= 75 ? ANSI_YELLOW : ANSI_DIM)));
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
}

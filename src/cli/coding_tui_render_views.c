#include "cli/coding_tui_priv.h"
#include "cli/coding_config.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void
tui_render_build_overlay_lines_locked(tui_app_t*  app,
                                      vlines_t*   ap_lines,
                                      int         cols,
                                      const char* accent,
                                      int*        out_ap_fb_cursor_col)
{
    if (!app || !ap_lines) {
        return;
    }
    if (out_ap_fb_cursor_col) {
        *out_ap_fb_cursor_col = 1;
    }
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

    if (ap_pending) {
        sbuf_t top_hdr = {0};
        sb_append(&top_hdr, "╭─ Approval Required ");
        int hw = utf8_display_width(top_hdr.data, top_hdr.len);
        for (int k = hw; k < cols - 1; k++) {
            sb_append(&top_hdr, "─");
        }
        sb_append(&top_hdr, "╮");
        vl_push_wrapped(ap_lines, "", ANSI_BOLD ANSI_YELLOW, top_hdr.data ? top_hdr.data : "╭─ Approval╮", cols);
        sb_free(&top_hdr);
        char s1[384];
        snprintf(s1, sizeof(s1), "Tool: %s  Reason: %s", ap_req.tool_name, ap_req.reason);
        vl_push_wrapped(ap_lines, "│ ", ANSI_YELLOW, s1, cols);
        if (ap_req.command[0]) {
            char sc[1100];
            snprintf(sc, sizeof(sc), "Command: %s", ap_req.command);
            vl_push_wrapped(ap_lines, "│ ", ANSI_BOLD ANSI_WHITE, sc, cols);
        }
        if (ap_req.path[0]) {
            char sp[1100];
            snprintf(sp, sizeof(sp), "Path: %s", ap_req.path);
            vl_push_wrapped(ap_lines, "│ ", ANSI_CYAN, sp, cols);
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
                vl_push_wrapped(ap_lines, "│ ", ds, dline, cols);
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
            (*out_ap_fb_cursor_col) = pcols + tcols + 1;
            if ((*out_ap_fb_cursor_col) > cols) {
                (*out_ap_fb_cursor_col) = cols;
            }
            vl_push_owned(ap_lines, fb_line.data ? fb_line.data : strdup(""));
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
            vl_push_owned(ap_lines, bar.data ? bar.data : strdup(""));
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
        vl_push_wrapped(ap_lines, "", ANSI_BOLD ANSI_CYAN, top_hdr.data ? top_hdr.data : "╭─ Select╮", cols);
        sb_free(&top_hdr);

        if (app->modal_filterable) {
            sbuf_t fl = {0};
            sb_printf(&fl, "Filter: %s", app->modal_filter.data ? app->modal_filter.data : "");
            vl_push_wrapped(ap_lines, "│ ", ANSI_WHITE, fl.data ? fl.data : "Filter:", cols);
            sb_free(&fl);
        }

        if (fcnt == 0) {
            vl_push_wrapped(ap_lines, "│ ", ANSI_DIM, "(no matching items)", cols);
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
                vl_push_owned(ap_lines, row.data ? row.data : strdup(""));
            }
        }

        sbuf_t bot = {0};
        sb_append(&bot, "╰─ ↑/↓ select · Enter confirm · Esc cancel ");
        int bw = utf8_display_width(bot.data, bot.len);
        for (int k = bw; k < cols - 1; k++) {
            sb_append(&bot, "─");
        }
        sb_append(&bot, "╯");
        vl_push_wrapped(ap_lines, "", ANSI_DIM ANSI_CYAN, bot.data ? bot.data : "╰──╯", cols);
        sb_free(&bot);
    } else if (ui_pending) {
        sbuf_t top_hdr = {0};
        sb_printf(&top_hdr, "╭─ Question %d/%d: %.48s ", ui_q_idx + 1, ui_q_cnt > 0 ? ui_q_cnt : 1, ui_q.header);
        int hw = utf8_display_width(top_hdr.data, top_hdr.len);
        for (int k = hw; k < cols - 1; k++) {
            sb_append(&top_hdr, "─");
        }
        sb_append(&top_hdr, "╮");
        vl_push_wrapped(ap_lines, "", accent, top_hdr.data ? top_hdr.data : "╭─ Question╮", cols);
        sb_free(&top_hdr);
        vl_push_wrapped(ap_lines, "│ ", ANSI_BOLD ANSI_WHITE, ui_q.question, cols);
        for (int oi = 0; oi < ui_q.opt_count; oi++) {
            bool   sel = (!ui_custom && oi == ui_opt_sel);
            sbuf_t row = {0};
            sb_append(&row, sel ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_WHITE);
            sb_printf(&row, "│ %s [%d] %s", sel ? "▸" : " ", oi + 1, ui_q.opt_labels[oi]);
            if (ui_q.opt_descs[oi][0]) {
                sb_printf(&row, " — %s", ui_q.opt_descs[oi]);
            }
            sb_append(&row, ANSI_RESET);
            vl_push_owned(ap_lines, row.data ? row.data : strdup(""));
        }
        {
            bool   sel = (ui_custom || ui_opt_sel == ui_q.opt_count);
            sbuf_t row = {0};
            sb_append(&row, sel ? ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE : ANSI_DIM);
            sb_printf(&row, "│ %s [Other] Type a custom answer", sel ? "▸" : " ");
            sb_append(&row, ANSI_RESET);
            vl_push_owned(ap_lines, row.data ? row.data : strdup(""));
        }
        sbuf_t bot = {0};
        sb_append(&bot, ui_custom ? "╰─ Type answer · Enter submit · Esc back " : "╰─ ↑/↓ or 1-6 select · Enter confirm · Esc cancel ");
        int bw = utf8_display_width(bot.data, bot.len);
        for (int k = bw; k < cols - 1; k++) {
            sb_append(&bot, "─");
        }
        sb_append(&bot, "╯");
        vl_push_wrapped(ap_lines, "", ANSI_DIM, bot.data ? bot.data : "╰──╯", cols);
        sb_free(&bot);
    }

}

void
tui_render_build_transcript_lines_locked(tui_app_t* app,
                                         vlines_t*  vl,
                                         int        cols,
                                         bool       show_think,
                                         bool       expand)
{
    if (!app || !vl) {
        return;
    }
    for (size_t i = 0; i < app->entry_count; i++) {
        tui_entry_t* e = &app->entries[i];
        e->render_line_start = (int)vl->count;
        if (!expand && tui_is_exploration_tool_entry(e)) {
            size_t j = i + 1;
            while (j < app->entry_count && tui_is_exploration_tool_entry(&app->entries[j])) {
                app->entries[j].render_line_start = (int)vl->count;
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
                vl_push_wrapped(vl, "  ", ANSI_DIM, sum, cols);
                i = j - 1;
                continue;
            }
        }
        switch (e->kind) {
        case ENTRY_BANNER:
            tui_render_banner_card(vl, app, cols);
            vl_push_owned(vl, strdup(""));
            break;
        case ENTRY_USER:
            vl_push_wrapped(vl, "› ", ANSI_BOLD ANSI_CYAN, e->text.data ? e->text.data : "", cols);
            vl_push_owned(vl, strdup(""));
            break;
        case ENTRY_ASSISTANT:
            tui_render_assistant_markdown(vl, e->text.data ? e->text.data : "", cols);
            vl_push_owned(vl, strdup(""));
            break;
        case ENTRY_THINKING:
            if (show_think && e->text.data && e->text.len > 0) {
                vl_push_wrapped(vl, "  · thinking: ", ANSI_DIM, e->text.data, cols);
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
            vl_push_wrapped(vl,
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
                    vl_push_wrapped(vl, "    │ ", ANSI_DIM, "... (earlier output hidden — Ctrl+O expand)", cols);
                }
                vl_push_wrapped(vl, "    │ ", ANSI_DIM, op + tail_start, cols);
            }
            if (e->done && e->text.data && e->text.len > 0 && (expand || e->is_err)) {
                vl_push_wrapped(vl, "    → ", e->is_err ? ANSI_RED : ANSI_DIM, e->text.data, cols);
            }
            break;
        }
        case ENTRY_DIFF:
            tui_render_diff_lines(vl, e->title, e->text.data ? e->text.data : "", cols, expand);
            vl_push_owned(vl, strdup(""));
            break;
        case ENTRY_PLAN:
            tui_render_plan_lines(vl, e->text.data ? e->text.data : "", cols);
            vl_push_owned(vl, strdup(""));
            break;
        case ENTRY_COMPACT: {
            char hdr[220];
            snprintf(hdr,
                     sizeof(hdr),
                     "──── ✦ %s ────",
                     e->title[0] ? e->title : "Context compacted");
            vl_push_wrapped(vl, "  ", ANSI_CYAN, hdr, cols);
            if (expand && e->text.data && e->text.len > 0) {
                vl_push_wrapped(vl, "  │ ", ANSI_DIM, e->text.data, cols);
            }
            vl_push_owned(vl, strdup(""));
            break;
        }
        case ENTRY_ERROR:
            vl_push_wrapped(vl, "✗ ", ANSI_BOLD ANSI_RED, e->text.data ? e->text.data : "", cols);
            vl_push_owned(vl, strdup(""));
            break;
        case ENTRY_SYSTEM:
        default:
            vl_push_wrapped(vl, "  ", ANSI_DIM, e->text.data ? e->text.data : "", cols);
            break;
        }
    }
}

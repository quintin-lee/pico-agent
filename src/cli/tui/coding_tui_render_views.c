#include "cli/tui/coding_tui_priv.h"
#include "cli/config/coding_config.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void
tui_render_build_overlay_lines_locked(tui_app_t*         app,
                                      vlines_t*          ap_lines,
                                      int                cols,
                                      const tui_theme_t* th,
                                      int*               out_ap_fb_cursor_col)
{
    if (!app || !ap_lines) {
        return;
    }
    if (!th) {
        th = tui_theme_for_app(app);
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
        sbuf_t hdr_sty = {0};
        sb_printf(&hdr_sty, ANSI_BOLD "%s", th->warning);
        vl_push_wrapped(ap_lines, "", hdr_sty.data ? hdr_sty.data : th->warning, top_hdr.data ? top_hdr.data : "╭─ Approval╮", cols);
        sb_free(&hdr_sty);
        sb_free(&top_hdr);
        char s1[384];
        snprintf(s1, sizeof(s1), "Tool: %s  Reason: %s", ap_req.tool_name, ap_req.reason);
        vl_push_wrapped(ap_lines, "│ ", th->warning, s1, cols);
        if (ap_req.command[0]) {
            char sc[1100];
            snprintf(sc, sizeof(sc), "Command: %s", ap_req.command);
            vl_push_wrapped(ap_lines, "│ ", th->text_bold, sc, cols);
        }
        if (ap_req.path[0]) {
            char sp[1100];
            snprintf(sp, sizeof(sp), "Path: %s", ap_req.path);
            vl_push_wrapped(ap_lines, "│ ", th->accent, sp, cols);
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
                const char* ds = dline[0] == '+' ? th->success : (dline[0] == '-' ? th->error : th->muted);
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
            sb_append(&fb_line, th->error_bold);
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
                    sb_append(&bar, th->bg_selected);
                } else {
                    sb_append(&bar, th->muted);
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
        vl_push_wrapped(ap_lines, "", th->accent_bold, top_hdr.data ? top_hdr.data : "╭─ Select╮", cols);
        sb_free(&top_hdr);

        if (app->modal_filterable) {
            sbuf_t fl = {0};
            sb_printf(&fl, "Filter: %s", app->modal_filter.data ? app->modal_filter.data : "");
            vl_push_wrapped(ap_lines, "│ ", th->text, fl.data ? fl.data : "Filter:", cols);
            sb_free(&fl);
        }

        if (fcnt == 0) {
            vl_push_wrapped(ap_lines, "│ ", th->muted, "(no matching items)", cols);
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
                sb_append(&row, selected ? th->bg_selected : th->text);
                sb_append(&row, "│ ");
                int w = sb_append_clipped(&row, prefix, cols - 2);
                if (app->modal_kind == MODAL_THEME) {
                    char lbl_aligned[32];
                    snprintf(lbl_aligned, sizeof(lbl_aligned), "%-11.24s", it->label);
                    w += sb_append_clipped(&row, lbl_aligned, cols - 2 - w > 0 ? cols - 2 - w : 0);
                    if (w + 6 < cols - 2) {
                        const tui_theme_t* cand = tui_theme_get(it->value);
                        sb_append_n(&row, " ", 1);
                        w += 1;
                        if (cand->is_mono) {
                            sb_append(&row, "○○○○");
                        } else {
                            sb_append(&row, cand->accent);
                            sb_append(&row, "●");
                            sb_append(&row, cand->success);
                            sb_append(&row, "●");
                            sb_append(&row, cand->warning);
                            sb_append(&row, "●");
                            sb_append(&row, cand->secondary);
                            sb_append(&row, "●");
                        }
                        w += 4;
                        sb_append(&row, selected ? th->bg_selected : th->text);
                    }
                } else {
                    w += sb_append_clipped(&row, it->label, cols - 2 - w > 0 ? cols - 2 - w : 0);
                }
                if (it->desc[0] && w + 3 < cols - 2) {
                    if (!selected) {
                        sb_append(&row, th->muted);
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
        vl_push_wrapped(ap_lines, "", th->border_dim, bot.data ? bot.data : "╰──╯", cols);
        sb_free(&bot);
    } else if (ui_pending) {
        sbuf_t top_hdr = {0};
        sb_printf(&top_hdr, "╭─ Question %d/%d: %.48s ", ui_q_idx + 1, ui_q_cnt > 0 ? ui_q_cnt : 1, ui_q.header);
        int hw = utf8_display_width(top_hdr.data, top_hdr.len);
        for (int k = hw; k < cols - 1; k++) {
            sb_append(&top_hdr, "─");
        }
        sb_append(&top_hdr, "╮");
        vl_push_wrapped(ap_lines, "", th->accent_bold, top_hdr.data ? top_hdr.data : "╭─ Question╮", cols);
        sb_free(&top_hdr);
        vl_push_wrapped(ap_lines, "│ ", th->text_bold, ui_q.question, cols);
        for (int oi = 0; oi < ui_q.opt_count; oi++) {
            bool   sel = (!ui_custom && oi == ui_opt_sel);
            sbuf_t row = {0};
            sb_append(&row, sel ? th->bg_selected : th->text);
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
            sb_append(&row, sel ? th->bg_selected : th->muted);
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
        vl_push_wrapped(ap_lines, "", th->muted, bot.data ? bot.data : "╰──╯", cols);
        sb_free(&bot);
    }

}

static bool
is_whitespace_only(const char* s)
{
    if (!s) {
        return true;
    }
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    return *s == '\0';
}

static void
vl_ensure_blank_sep(vlines_t* vl)
{
    if (vl && vl->count > 0 && vl->items[vl->count - 1].text &&
        vl->items[vl->count - 1].text[0] != '\0') {
        vl_push_owned(vl, strdup(""));
    }
}

static bool
has_following_plan_entry(const tui_app_t* app, size_t idx)
{
    if (!app) {
        return false;
    }
    for (size_t k = idx + 1; k < app->entry_count; k++) {
        const tui_entry_t* ke = &app->entries[k];
        if (ke->kind == ENTRY_PLAN) {
            return true;
        }
        if (ke->kind == ENTRY_USER) {
            return false;
        }
        if (ke->kind == ENTRY_ASSISTANT && !is_whitespace_only(ke->text.data)) {
            return false;
        }
    }
    return false;
}

static void
tui_sanitize_single_line(const char* src, sbuf_t* out)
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

static void
tui_render_tool_entry_header(vlines_t* vl, const tui_entry_t* e, int cols, bool expand, const tui_theme_t* th)
{
    const char* icon = e->done ? (e->is_err ? "✗" : "✓") : "⟳";
    const char* icon_sty = e->is_err ? th->error_bold : (e->done ? th->success : th->warning);
    const char* name_sty = e->is_err ? th->error_bold : ANSI_BOLD;

    sbuf_t title_clean = {0};
    tui_sanitize_single_line(e->title, &title_clean);
    const char* title = (title_clean.data && title_clean.len > 0) ? title_clean.data : "tool";

    sbuf_t args_clean = {0};
    tui_sanitize_single_line(e->args, &args_clean);
    const char* args = (args_clean.data && args_clean.len > 0) ? args_clean.data : "";

    char dur[32] = {0};
    if (e->done && e->elapsed_ms >= 0) {
        if (e->elapsed_ms < 1000) {
            snprintf(dur, sizeof(dur), " (%lldms)", (long long)e->elapsed_ms);
        } else {
            snprintf(dur, sizeof(dur), " (%.1fs)", (double)e->elapsed_ms / 1000.0);
        }
    }

    /* Split optional leading [badge] token (e.g. [explorer]) */
    const char* badge_end = NULL;
    const char* rest = args;
    if (args[0] == '[') {
        const char* rb = strchr(args + 1, ']');
        if (rb && (size_t)(rb - args) < 32 && (rb[1] == '\0' || rb[1] == ' ')) {
            badge_end = rb + 1;
            rest = badge_end;
            while (*rest == ' ') {
                rest++;
            }
        }
    }

    if (!expand) {
        int icon_w = utf8_display_width(icon, strlen(icon));
        int title_w = utf8_display_width(title, strlen(title));
        int dur_w = utf8_display_width(dur, strlen(dur));
        int fixed_w = 2 + icon_w + 1 + title_w + dur_w;
        if (fixed_w <= cols) {
            sbuf_t line = {0};
            sb_append(&line, "  ");
            sb_append(&line, icon_sty);
            sb_append(&line, icon);
            sb_append(&line, ANSI_RESET " ");
            sb_append(&line, name_sty);
            sb_append(&line, title);
            sb_append(&line, ANSI_RESET);

            int avail = cols - fixed_w - 1;
            if (args[0] && avail > 0) {
                sb_append_n(&line, " ", 1);
                if (badge_end) {
                    size_t blen = (size_t)(badge_end - args);
                    char   badge_buf[40];
                    if (blen >= sizeof(badge_buf)) {
                        blen = sizeof(badge_buf) - 1;
                    }
                    memcpy(badge_buf, args, blen);
                    badge_buf[blen] = '\0';
                    sb_append(&line, th->accent);
                    int bw = sb_append_clipped_ellipsis(&line, badge_buf, avail);
                    sb_append(&line, ANSI_RESET);
                    if (rest[0] && avail - bw >= 2) {
                        sb_append_n(&line, " ", 1);
                        sb_append(&line, th->muted);
                        (void)sb_append_clipped_ellipsis(&line, rest, avail - bw - 1);
                        sb_append(&line, ANSI_RESET);
                    }
                } else {
                    (void)sb_append_clipped_ellipsis(&line, args, avail);
                }
            }
            if (dur[0]) {
                sb_append(&line, th->muted);
                sb_append(&line, dur);
                sb_append(&line, ANSI_RESET);
            }
            vl_push_owned(vl, line.data ? line.data : strdup(""));
            sb_free(&title_clean);
            sb_free(&args_clean);
            return;
        }
    }

    sbuf_t full = {0};
    sb_append(&full, icon_sty);
    sb_append(&full, icon);
    sb_append(&full, ANSI_RESET " ");
    sb_append(&full, name_sty);
    sb_append(&full, title);
    sb_append(&full, ANSI_RESET);
    if (args[0]) {
        sb_append_n(&full, " ", 1);
        if (badge_end) {
            sb_append(&full, th->accent);
            sb_append_n(&full, args, (size_t)(badge_end - args));
            sb_append(&full, ANSI_RESET);
            if (rest[0]) {
                sb_append(&full, " ");
                sb_append(&full, th->muted);
                sb_append(&full, rest);
                sb_append(&full, ANSI_RESET);
            }
        } else {
            sb_append(&full, args);
        }
    }
    if (dur[0]) {
        sb_append(&full, th->muted);
        sb_append(&full, dur);
        sb_append(&full, ANSI_RESET);
    }
    vl_push_wrapped_styled_cont(vl, "  ", "    ", "", full.data ? full.data : "", cols);
    sb_free(&full);
    sb_free(&title_clean);
    sb_free(&args_clean);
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
    const tui_theme_t* th = tui_theme_for_app(app);
    bool               agent_header_shown = false;
    int  prev_block = 0; /* 0=none, 1=banner/user, 2=assistant, 3=tools, 4=plan/diff/compact, 5=system/error */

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
                pos += (size_t)snprintf(sum + pos, sizeof(sum) - pos, "Explored ");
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
                if (!agent_header_shown) {
                    vl_ensure_blank_sep(vl);
                    vl_push_wrapped(vl, "", th->agent, "◆ Agent", cols);
                    agent_header_shown = true;
                    prev_block = 0;
                } else if (prev_block != 3) {
                    vl_ensure_blank_sep(vl);
                }
                sbuf_t estyled = {0};
                sb_append(&estyled, th->success);
                sb_append(&estyled, "✓ " ANSI_RESET);
                sb_append(&estyled, th->muted);
                sb_append(&estyled, sum);
                sb_append(&estyled, ANSI_RESET);
                vl_push_wrapped_styled_cont(vl, "  ", "    ", "", estyled.data ? estyled.data : "", cols);
                sb_free(&estyled);
                prev_block = 3;
                i = j - 1;
                continue;
            }
        }
        switch (e->kind) {
        case ENTRY_BANNER:
            tui_render_banner_card(vl, app, cols);
            agent_header_shown = false;
            prev_block = 1;
            break;
        case ENTRY_USER:
            vl_ensure_blank_sep(vl);
            vl_push_wrapped_cont(vl, "› ", "  ", th->user, e->text.data ? e->text.data : "", cols);
            agent_header_shown = false;
            prev_block = 1;
            break;
        case ENTRY_ASSISTANT:
            if (is_whitespace_only(e->text.data)) {
                break;
            }
            if (!agent_header_shown) {
                vl_ensure_blank_sep(vl);
                vl_push_wrapped(vl, "", th->agent, "◆ Agent", cols);
                agent_header_shown = true;
                prev_block = 0;
            } else {
                vl_ensure_blank_sep(vl);
            }
            tui_render_assistant_markdown(vl, e->text.data, cols, false, th);
            prev_block = 2;
            break;
        case ENTRY_THINKING:
            if (show_think && !is_whitespace_only(e->text.data)) {
                if (!agent_header_shown) {
                    vl_ensure_blank_sep(vl);
                    vl_push_wrapped(vl, "", th->agent, "◆ Agent", cols);
                    agent_header_shown = true;
                    prev_block = 0;
                } else if (prev_block != 3) {
                    vl_ensure_blank_sep(vl);
                }
                vl_push_wrapped_cont(vl, "  · thinking: ", "    ", th->muted, e->text.data, cols);
                prev_block = 3;
            }
            break;
        case ENTRY_TOOL: {
            if (!expand && e->done && !e->is_err &&
                strcmp(e->title, "update_plan") == 0 &&
                has_following_plan_entry(app, i)) {
                break;
            }
            if (!agent_header_shown) {
                vl_ensure_blank_sep(vl);
                vl_push_wrapped(vl, "", th->agent, "◆ Agent", cols);
                agent_header_shown = true;
                prev_block = 0;
            } else if (prev_block != 3) {
                vl_ensure_blank_sep(vl);
            }
            tui_render_tool_entry_header(vl, e, cols, expand, th);
            if (e->output.data && e->output.len > 0 &&
                (expand || e->is_err || !e->done || e->always_preview)) {
                const char* op = e->output.data;
                size_t      olen = e->output.len;
                if (e->always_preview && !expand && !e->is_err && e->done) {
                    int    max_head = 12;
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
                        char* htmp = (char*)malloc(head_end + 1);
                        if (htmp) {
                            memcpy(htmp, op, head_end);
                            htmp[head_end] = '\0';
                            vl_push_wrapped(vl, "    │ ", th->muted, htmp, cols);
                            free(htmp);
                        }
                        vl_push_wrapped(vl, "    │ ", th->muted, "... (more hidden — Ctrl+O expand)", cols);
                    } else {
                        vl_push_wrapped(vl, "    │ ", th->muted, op, cols);
                    }
                } else {
                    int    max_tail = expand ? 100000 : (e->is_err ? 8 : 4);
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
                        vl_push_wrapped(vl, "    │ ", th->muted, "... (earlier output hidden — Ctrl+O expand)", cols);
                    }
                    vl_push_wrapped(vl, "    │ ", th->muted, op + tail_start, cols);
                }
            }
            if (e->done && e->text.data && e->text.len > 0 &&
                (expand || e->is_err ||
                 strcmp(e->title, "web_search") == 0 ||
                 strcmp(e->title, "fetch_webpage") == 0)) {
                vl_push_wrapped_cont(vl, "    → ", "      ", e->is_err ? th->error : th->muted, e->text.data, cols);
            }
            prev_block = 3;
            break;
        }
        case ENTRY_DIFF:
            if (!agent_header_shown) {
                vl_ensure_blank_sep(vl);
                vl_push_wrapped(vl, "", th->agent, "◆ Agent", cols);
                agent_header_shown = true;
                prev_block = 0;
            } else {
                vl_ensure_blank_sep(vl);
            }
            tui_render_diff_lines(vl, e->title, e->text.data ? e->text.data : "", cols, expand, th);
            prev_block = 4;
            break;
        case ENTRY_PLAN:
            if (!agent_header_shown) {
                vl_ensure_blank_sep(vl);
                vl_push_wrapped(vl, "", th->agent, "◆ Agent", cols);
                agent_header_shown = true;
                prev_block = 0;
            } else {
                vl_ensure_blank_sep(vl);
            }
            tui_render_plan_lines(vl, e->text.data ? e->text.data : "", cols, th);
            prev_block = 4;
            break;
        case ENTRY_COMPACT: {
            vl_ensure_blank_sep(vl);
            char hdr[220];
            snprintf(hdr,
                     sizeof(hdr),
                     "──── ✦ %s ────",
                     e->title[0] ? e->title : "Context compacted");
            vl_push_wrapped(vl, "  ", th->accent, hdr, cols);
            if (expand && e->text.data && e->text.len > 0) {
                vl_push_wrapped(vl, "  │ ", th->muted, e->text.data, cols);
            }
            prev_block = 4;
            break;
        }
        case ENTRY_ERROR:
            vl_ensure_blank_sep(vl);
            vl_push_wrapped_cont(vl, "✗ ", "  ", th->error_bold, e->text.data ? e->text.data : "", cols);
            prev_block = 5;
            break;
        case ENTRY_SYSTEM:
        default:
            if (prev_block == 1 || prev_block == 2 || prev_block == 4) {
                vl_ensure_blank_sep(vl);
            }
            vl_push_wrapped(vl, "  ", th->muted, e->text.data ? e->text.data : "", cols);
            prev_block = 5;
            break;
        }
    }
}

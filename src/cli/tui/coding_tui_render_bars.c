#include "cli/tui/coding_tui_render_priv.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static const char* const k_render_spin[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

void
coding_tui_render_priv_build_header_strings(const tui_app_t* app,
                                            bool             show_git,
                                            bool             show_effort,
                                            bool             ws_on,
                                            bool             ap_pending,
                                            bool             ui_pending,
                                            bool             running,
                                            bool             shell_run,
                                            bool             web_run,
                                            time_t           turn_start,
                                            int              spin,
                                            const char*      mode_name,
                                            char*            header_left,
                                            size_t           header_cap,
                                            char*            status_right,
                                            size_t           status_cap)
{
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
    snprintf(header_left,
             header_cap,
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

    if (ap_pending) {
        snprintf(status_right, status_cap, " ⚠ APPROVAL ");
    } else if (ui_pending) {
        snprintf(status_right, status_cap, " ? INPUT ");
    } else if (running) {
        long elapsed = (long)(time(NULL) - turn_start);
        if (elapsed < 0) {
            elapsed = 0;
        }
        snprintf(status_right,
                 status_cap,
                 " %s %s %lds ",
                 k_render_spin[spin % 10],
                 shell_run ? "sh" : (web_run ? "web" : "run"),
                 elapsed);
    } else {
        snprintf(status_right, status_cap, " ● %s ", mode_name);
    }
}

void
coding_tui_render_priv_append_header_and_sep(sbuf_t*            frame,
                                             const tui_app_t*   app,
                                             const tui_theme_t* th,
                                             int                header_rows,
                                             int                rows,
                                             int                cols,
                                             int*               cur_row,
                                             const char*        header_left,
                                             const char*        status_right,
                                             bool               ap_pending,
                                             bool               running)
{
    /* Row 1: Header bar (clear-first row positioning prevents xenl last-column erasure) */
    if (header_rows >= 1 && *cur_row <= rows) {
        sb_printf(frame, "\x1b[%d;1H\x1b[2K", (*cur_row)++);
        sb_append(frame, th->bg_header);
        sb_append(frame, th->header_fg);
        int right_w = utf8_display_width(status_right, strlen(status_right));
        if (right_w > cols) {
            right_w = cols;
        }
        int max_left = cols - right_w;
        int printed_w = (max_left > 0) ? sb_append_clipped(frame, header_left, max_left) : 0;
        for (int pad = printed_w; pad < cols - right_w; pad++) {
            sb_append_n(frame, " ", 1);
        }
        if (ap_pending) {
            sb_append(frame, th->warning);
        } else if (running) {
            sb_append(frame, th->accent);
        } else if (app->sandbox == AI_SANDBOX_READ_ONLY) {
            sb_append(frame, th->info);
        } else if (app->approval == AI_APPROVAL_NEVER) {
            sb_append(frame, th->secondary);
        } else {
            sb_append(frame, th->success);
        }
        if (right_w > 0) {
            sb_append_clipped(frame, status_right, right_w);
        }
        sb_append(frame, ANSI_RESET);
    }

    /* Row 2: Separator */
    if (header_rows >= 2 && *cur_row <= rows) {
        sb_printf(frame, "\x1b[%d;1H\x1b[2K", (*cur_row)++);
        sb_append(frame, th->divider);
        for (int i = 0; i < cols; i++) {
            sb_append(frame, "─");
        }
        sb_append(frame, ANSI_RESET);
    }
}

void
coding_tui_render_priv_append_popup_rows(sbuf_t*            frame,
                                         const tui_app_t*   app,
                                         const tui_theme_t* th,
                                         popup_kind_t       pkind,
                                         const int*         hint_indices,
                                         int                hint_vis,
                                         int                rows,
                                         int                cols,
                                         int*               cur_row)
{
    for (int i = 0; i < hint_vis && *cur_row <= rows; i++) {
        sb_printf(frame, "\x1b[%d;1H\x1b[2K", (*cur_row)++);
        bool selected = (i == app->popup_sel);
        if (pkind == POPUP_SLASH) {
            const slash_cmd_t* sc = &k_slash_cmds[hint_indices[i]];
            char               row_plain[256];
            snprintf(row_plain, sizeof(row_plain), "  %-12s %s", sc->cmd, sc->desc);
            sb_append(frame, selected ? th->bg_selected : th->bg_hint);
            sb_append_clipped(frame, row_plain, cols);
            sb_append(frame, ANSI_RESET);
        } else if (pkind == POPUP_AT_FILE && i < app->at_cache_count) {
            char row_plain[512];
            snprintf(row_plain, sizeof(row_plain), "  @%s", app->at_cache_items[i]);
            sb_append(frame, selected ? th->bg_selected : th->bg_hint);
            sb_append_clipped(frame, row_plain, cols);
            sb_append(frame, ANSI_RESET);
        } else if (pkind == POPUP_SKILL && i < app->skill_cache_count) {
            char row_plain[320];
            snprintf(row_plain, sizeof(row_plain), "  $%-16s %s", app->skill_cache_names[i], app->skill_cache_descs[i]);
            sb_append(frame, selected ? th->bg_selected : th->bg_hint);
            sb_append_clipped(frame, row_plain, cols);
            sb_append(frame, ANSI_RESET);
        } else if (pkind == POPUP_PROMPT && i < app->skill_cache_count) {
            char row_plain[320];
            snprintf(row_plain, sizeof(row_plain), "  /prompts:%-14s %s", app->skill_cache_names[i], app->skill_cache_descs[i]);
            sb_append(frame, selected ? th->bg_selected : th->bg_hint);
            sb_append_clipped(frame, row_plain, cols);
            sb_append(frame, ANSI_RESET);
        }
    }
}

void
coding_tui_render_priv_append_status_and_queued(sbuf_t*            frame,
                                                const tui_app_t*   app,
                                                const tui_theme_t* th,
                                                int                status_vis,
                                                int                queued_vis,
                                                bool               dock_shows_plan,
                                                time_t             turn_start,
                                                int                spin,
                                                int                rows,
                                                int                cols,
                                                int*               cur_row)
{
    /* Live working status row above composer */
    if (status_vis && *cur_row <= rows) {
        sb_printf(frame, "\x1b[%d;1H\x1b[2K", (*cur_row)++);
        long elapsed = (long)(time(NULL) - turn_start);
        if (elapsed < 0) {
            elapsed = 0;
        }
        char sline[320];
        if (!dock_shows_plan && app->active_plan_summary[0]) {
            snprintf(sline,
                     sizeof(sline),
                     "  %s %s · %.96s (%lds · esc to interrupt)",
                     k_render_spin[spin % 10],
                     app->active_status_text[0] ? app->active_status_text : "Working",
                     app->active_plan_summary,
                     elapsed);
        } else {
            snprintf(sline,
                     sizeof(sline),
                     "  %s %s (%lds · esc to interrupt)",
                     k_render_spin[spin % 10],
                     app->active_status_text[0] ? app->active_status_text : "Working",
                     elapsed);
        }
        sb_append(frame, th->accent);
        sb_append_clipped(frame, sline, cols);
        sb_append(frame, ANSI_RESET);
    }

    /* Queued follow-up / steer prompt banner */
    if (queued_vis && *cur_row <= rows) {
        sb_printf(frame, "\x1b[%d;1H\x1b[2K", (*cur_row)++);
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
        sb_append(frame, th->warning);
        sb_append_clipped(frame, qline, cols);
        sb_append(frame, ANSI_RESET);
    }
}

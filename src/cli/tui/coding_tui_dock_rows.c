#include "cli/tui/coding_tui_dock_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void
coding_tui_dock_priv_sanitize_one_line(const char* src, sbuf_t* out)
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

void
coding_tui_dock_priv_push_border(vlines_t*          vl,
                                 const char*        corner,
                                 const char*        title,
                                 const char*        title_style,
                                 int                cols,
                                 const tui_theme_t* th)
{
    sbuf_t line = {0};
    sb_append(&line, "  ");
    int used = 2;
    sb_append(&line, th->border_dim);
    int cw = sb_append_clipped(&line, corner, cols - used);
    sb_append(&line, ANSI_RESET);
    used += cw;

    if (title && title[0] && cols - used >= 4) {
        sb_append_n(&line, " ", 1);
        used += 1;
        int max_title = cols - used - 1;
        if (max_title > 0) {
            sb_append(&line, title_style ? title_style : th->accent_bold);
            int tw = sb_append_clipped_ellipsis(&line, title, max_title);
            sb_append(&line, ANSI_RESET);
            used += tw;
        }
        if (used < cols) {
            sb_append_n(&line, " ", 1);
            used += 1;
        }
    }
    int fill_to = cols > 2 ? cols - 1 : cols;
    if (used < fill_to) {
        sb_append(&line, th->border_dim);
        while (used < fill_to) {
            sb_append(&line, "─");
            used += 1;
        }
        sb_append(&line, ANSI_RESET);
    }
    vl_push_owned(vl, line.data ? line.data : strdup(""));
}

void
coding_tui_dock_priv_push_plan_step(vlines_t*          vl,
                                    const char*        status,
                                    const char*        step,
                                    int                cols,
                                    const tui_theme_t* th)
{
    sbuf_t clean = {0};
    coding_tui_dock_priv_sanitize_one_line(step ? step : "", &clean);
    const char* txt = clean.data ? clean.data : "";

    sbuf_t line = {0};
    sb_append(&line, "  ");
    sb_append(&line, th->border_dim);
    sb_append(&line, "│ " ANSI_RESET);
    int avail = cols - 6;
    if (avail < 0) {
        avail = 0;
    }
    if (status && strcmp(status, "completed") == 0) {
        sb_append(&line, th->success);
        sb_append(&line, "✔ " ANSI_RESET);
        sb_append(&line, th->muted);
    } else if (status && strcmp(status, "in_progress") == 0) {
        sb_append(&line, th->accent_bold);
        sb_append(&line, "▶ " ANSI_RESET ANSI_BOLD);
    } else {
        sb_append(&line, th->muted);
        sb_append(&line, "○ ");
    }
    if (avail > 0 && txt[0]) {
        (void)sb_append_clipped_ellipsis(&line, txt, avail);
    }
    sb_append(&line, ANSI_RESET);
    vl_push_owned(vl, line.data ? line.data : strdup(""));
    sb_free(&clean);
}

void
coding_tui_dock_priv_push_overflow(vlines_t*          vl,
                                   const char*        msg,
                                   int                cols,
                                   const tui_theme_t* th)
{
    sbuf_t line = {0};
    sb_append(&line, "  ");
    sb_append(&line, th->border_dim);
    sb_append(&line, "│ " ANSI_RESET);
    sb_append(&line, th->muted);
    sb_append(&line, "  ");
    int avail = cols - 6;
    if (avail > 0 && msg && msg[0]) {
        (void)sb_append_clipped_ellipsis(&line, msg, avail);
    }
    sb_append(&line, ANSI_RESET);
    vl_push_owned(vl, line.data ? line.data : strdup(""));
}

void
coding_tui_dock_priv_push_subagent_row(vlines_t*                     vl,
                                       const coding_subagent_info_t* sa,
                                       int                           cols,
                                       int                           spinner_idx,
                                       int64_t                       now_sec,
                                       const tui_theme_t*            th)
{
    static const char* const k_spin[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

    const char* glyph = "⊘";
    const char* gsty = th->warning;
    const char* id_sty = th->muted;
    if (sa->status == CODING_SUBAGENT_RUNNING) {
        glyph = k_spin[(spinner_idx >= 0 ? spinner_idx : 0) % 10];
        gsty = th->accent;
        id_sty = ANSI_BOLD;
    } else if (sa->status == CODING_SUBAGENT_COMPLETED) {
        glyph = "✔";
        gsty = th->success;
        id_sty = th->muted;
    } else if (sa->status == CODING_SUBAGENT_FAILED) {
        glyph = "✗";
        gsty = th->error;
        id_sty = th->error;
    }

    int64_t end_t = (sa->status == CODING_SUBAGENT_RUNNING || sa->finished_at <= 0)
                        ? now_sec
                        : sa->finished_at;
    int64_t dur_s = (sa->started_at > 0 && end_t >= sa->started_at) ? (end_t - sa->started_at) : 0;

    char suf[64] = {0};
    if (sa->tool_calls_count > 0) {
        snprintf(suf,
                 sizeof(suf),
                 " · %d %s · %llds",
                 sa->tool_calls_count,
                 sa->tool_calls_count == 1 ? "tool" : "tools",
                 (long long)dur_s);
    } else {
        snprintf(suf, sizeof(suf), " · %llds", (long long)dur_s);
    }
    int suf_w = utf8_display_width(suf, strlen(suf));
    if (cols - 6 - suf_w < 12) {
        suf[0] = '\0';
        suf_w = 0;
    }

    int    rem = cols - 6 - suf_w;
    sbuf_t line = {0};
    sb_append(&line, "  ");
    sb_append(&line, th->border_dim);
    sb_append(&line, "│ " ANSI_RESET);
    sb_append(&line, gsty);
    sb_append(&line, glyph);
    sb_append(&line, ANSI_RESET " ");

    if (rem > 0) {
        sb_append(&line, id_sty);
        int iw = sb_append_clipped_ellipsis(&line, sa->agent_id[0] ? sa->agent_id : "agent", rem);
        sb_append(&line, ANSI_RESET);
        rem -= iw;
    }

    if (sa->role[0] && rem >= 5) {
        char badge[80];
        snprintf(badge, sizeof(badge), "[%.60s]", sa->role);
        tui_utf8_trim_incomplete_tail(badge);
        size_t blen = strlen(badge);
        if (blen > 0 && badge[blen - 1] != ']') {
            if (blen + 1 < sizeof(badge)) {
                badge[blen++] = ']';
                badge[blen] = '\0';
            } else {
                badge[blen - 1] = ']';
            }
        }
        sb_append_n(&line, " ", 1);
        rem -= 1;
        sb_append(&line, th->accent);
        int bw = sb_append_clipped_ellipsis(&line, badge, rem);
        sb_append(&line, ANSI_RESET);
        rem -= bw;
    }

    sbuf_t detail_clean = {0};
    const char* detail_sty = th->muted;
    if (sa->status == CODING_SUBAGENT_RUNNING) {
        if (sa->current_tool[0]) {
            coding_tui_dock_priv_sanitize_one_line(sa->current_tool, &detail_clean);
            detail_sty = "";
        } else if (sa->task_preview[0]) {
            coding_tui_dock_priv_sanitize_one_line(sa->task_preview, &detail_clean);
            detail_sty = th->muted;
        } else {
            sb_append(&detail_clean, "working");
            detail_sty = th->muted;
        }
    } else if (sa->status == CODING_SUBAGENT_COMPLETED) {
        sb_append(&detail_clean, "done");
        detail_sty = th->muted;
    } else if (sa->status == CODING_SUBAGENT_FAILED) {
        coding_tui_dock_priv_sanitize_one_line(sa->error[0] ? sa->error : "failed", &detail_clean);
        detail_sty = th->error;
    } else {
        sb_append(&detail_clean, "cancelled");
        detail_sty = th->muted;
    }

    if (detail_clean.len > 0 && rem >= 3) {
        sb_append_n(&line, " ", 1);
        rem -= 1;
        if (detail_sty[0]) {
            sb_append(&line, detail_sty);
        }
        (void)sb_append_clipped_ellipsis(&line, detail_clean.data, rem);
        if (detail_sty[0]) {
            sb_append(&line, ANSI_RESET);
        }
    }
    sb_free(&detail_clean);

    if (suf[0]) {
        sb_append(&line, th->muted);
        sb_append(&line, suf);
        sb_append(&line, ANSI_RESET);
    }
    vl_push_owned(vl, line.data ? line.data : strdup(""));
}

void
coding_tui_dock_priv_format_sa_title(size_t running_sa,
                                     size_t done_sa,
                                     size_t failed_sa,
                                     char*  out,
                                     size_t cap)
{
    size_t pos = 0;
    pos += (size_t)snprintf(out + pos, cap - pos, "Subagents (");
    bool need_sep = false;
    if (running_sa > 0 && pos < cap) {
        pos += (size_t)snprintf(out + pos, cap - pos, "%zu running", running_sa);
        need_sep = true;
    }
    if (done_sa > 0 && pos < cap) {
        pos += (size_t)snprintf(
            out + pos, cap - pos, "%s%zu done", need_sep ? " · " : "", done_sa);
        need_sep = true;
    }
    if (failed_sa > 0 && pos < cap) {
        pos += (size_t)snprintf(
            out + pos, cap - pos, "%s%zu failed", need_sep ? " · " : "", failed_sa);
        need_sep = true;
    }
    if (!need_sep && pos < cap) {
        pos += (size_t)snprintf(out + pos, cap - pos, "0");
    }
    if (pos < cap) {
        snprintf(out + pos, cap - pos, ")");
    }
}

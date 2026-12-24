#include "cli/tui/coding_tui_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static bool
dock_is_ignored_sa(const tui_app_t* app, const char* agent_id)
{
    if (!app || !agent_id || !agent_id[0]) {
        return false;
    }
    for (size_t i = 0; i < app->turn_ignored_sa_count; i++) {
        if (strcmp(app->turn_ignored_sa_ids[i], agent_id) == 0) {
            return true;
        }
    }
    return false;
}

static void
dock_sanitize_one_line(const char* src, sbuf_t* out)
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

static int
dock_sa_priority(coding_subagent_status_t st)
{
    switch (st) {
    case CODING_SUBAGENT_RUNNING:
        return 0;
    case CODING_SUBAGENT_FAILED:
        return 1;
    case CODING_SUBAGENT_COMPLETED:
        return 2;
    case CODING_SUBAGENT_CANCELLED:
    default:
        return 3;
    }
}

static void
dock_push_border(vlines_t*          vl,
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

static void
dock_push_plan_step(vlines_t* vl, const char* status, const char* step, int cols, const tui_theme_t* th)
{
    sbuf_t clean = {0};
    dock_sanitize_one_line(step ? step : "", &clean);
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

static void
dock_push_overflow(vlines_t* vl, const char* msg, int cols, const tui_theme_t* th)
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

static void
dock_push_subagent_row(vlines_t*                     vl,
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
            dock_sanitize_one_line(sa->current_tool, &detail_clean);
            detail_sty = "";
        } else if (sa->task_preview[0]) {
            dock_sanitize_one_line(sa->task_preview, &detail_clean);
            detail_sty = th->muted;
        } else {
            sb_append(&detail_clean, "working");
            detail_sty = th->muted;
        }
    } else if (sa->status == CODING_SUBAGENT_COMPLETED) {
        sb_append(&detail_clean, "done");
        detail_sty = th->muted;
    } else if (sa->status == CODING_SUBAGENT_FAILED) {
        dock_sanitize_one_line(sa->error[0] ? sa->error : "failed", &detail_clean);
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

static void
dock_format_sa_title(size_t running_sa,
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

void
tui_render_build_dock_lines_locked(const tui_app_t*              app,
                                   const coding_subagent_info_t* sa_infos,
                                   size_t                        sa_count,
                                   vlines_t*                     dock_lines,
                                   int                           cols,
                                   int                           max_rows,
                                   int                           spinner_idx,
                                   bool*                         out_shows_plan,
                                   bool*                         out_has_running_sa)
{
    if (out_shows_plan) {
        *out_shows_plan = false;
    }
    if (out_has_running_sa) {
        *out_has_running_sa = false;
    }
    if (!app || !dock_lines) {
        return;
    }
    const tui_theme_t* th = tui_theme_for_app(app);

    const coding_subagent_info_t* vis_sa[CODING_SUBAGENT_MAX_SLOTS];
    size_t                        vis_sa_count = 0;
    size_t                        running_sa = 0;
    size_t                        done_sa = 0;
    size_t                        failed_sa = 0;

    for (size_t i = 0; i < sa_count && vis_sa_count < CODING_SUBAGENT_MAX_SLOTS; i++) {
        const coding_subagent_info_t* sa = &sa_infos[i];
        if (sa->status == CODING_SUBAGENT_RUNNING) {
            running_sa++;
            vis_sa[vis_sa_count++] = sa;
        } else if (!dock_is_ignored_sa(app, sa->agent_id)) {
            if (sa->status == CODING_SUBAGENT_COMPLETED) {
                done_sa++;
            } else if (sa->status == CODING_SUBAGENT_FAILED) {
                failed_sa++;
            }
            vis_sa[vis_sa_count++] = sa;
        }
    }
    if (out_has_running_sa) {
        *out_has_running_sa = (running_sa > 0);
    }

    bool task_active = (app->turn_running && !app->shell_mode && !app->compact_mode) ||
                       (running_sa > 0);
    if (!task_active || cols < 16 || max_rows <= 0) {
        return;
    }

    /* Stable sort visible subagents: RUNNING < FAILED < COMPLETED < CANCELLED */
    for (size_t i = 1; i < vis_sa_count; i++) {
        const coding_subagent_info_t* key = vis_sa[i];
        int                           kp = dock_sa_priority(key->status);
        size_t                        j = i;
        while (j > 0 && dock_sa_priority(vis_sa[j - 1]->status) > kp) {
            vis_sa[j] = vis_sa[j - 1];
            j--;
        }
        vis_sa[j] = key;
    }

    csilk_json_t*       parsed = NULL;
    const csilk_json_t* plan_arr = NULL;
    const char*         plan_expl = NULL;
    size_t              plan_total = 0;
    size_t              plan_done = 0;
    size_t              focus_idx = 0;
    bool                found_in_prog = false;
    bool                found_pending = false;

    if (app->turn_plan_active && app->active_plan_json[0]) {
        parsed = csilk_json_parse(app->active_plan_json);
        if (parsed && csilk_json_is_object(parsed)) {
            plan_expl = csilk_json_get_string(parsed, "explanation");
            const csilk_json_t* arr = csilk_json_get_array(parsed, "plan");
            if (arr && csilk_json_is_array(arr)) {
                plan_arr = arr;
                plan_total = csilk_json_array_size(arr);
                for (size_t i = 0; i < plan_total; i++) {
                    const csilk_json_t* it = csilk_json_array_get(arr, i);
                    const char*         st = it ? csilk_json_get_string(it, "status") : NULL;
                    if (st && strcmp(st, "completed") == 0) {
                        plan_done++;
                    } else if (st && strcmp(st, "in_progress") == 0 && !found_in_prog) {
                        focus_idx = i;
                        found_in_prog = true;
                    } else if (!found_in_prog && !found_pending) {
                        focus_idx = i;
                        found_pending = true;
                    }
                }
                if (plan_total > 0 && !found_in_prog && !found_pending) {
                    focus_idx = plan_total - 1;
                }
            }
        }
    }

    bool show_plan = (plan_total > 0);
    bool show_sa = (vis_sa_count > 0);
    if (!show_plan && !show_sa) {
        csilk_json_free(parsed);
        return;
    }

    int     overhead = (show_plan && show_sa) ? 3 : 2;
    int     min_content = (show_plan && show_sa) ? 2 : 1;
    int64_t now_sec = (int64_t)time(NULL);

    /* Ultra-compact fallback when vertical budget cannot fit box borders */
    if (max_rows < overhead + min_content) {
        int emitted = 0;
        if (show_plan && emitted < max_rows) {
            const csilk_json_t* it = csilk_json_array_get(plan_arr, focus_idx);
            const char*         step = it ? csilk_json_get_string(it, "step") : "";
            sbuf_t              sclean = {0};
            dock_sanitize_one_line(step ? step : "", &sclean);
            sbuf_t sum = {0};
            sb_printf(&sum, "Plan (%zu/%zu)", plan_done, plan_total);
            if (sclean.len > 0) {
                sb_append(&sum, " · ");
                sb_append(&sum, sclean.data);
            }
            sbuf_t line = {0};
            sb_append(&line, "  ");
            sb_append(&line, th->accent_bold);
            sb_append(&line, "▸ " ANSI_RESET);
            sb_append(&line, th->accent);
            (void)sb_append_clipped_ellipsis(&line, sum.data ? sum.data : "", cols > 4 ? cols - 4 : 0);
            sb_append(&line, ANSI_RESET);
            vl_push_owned(dock_lines, line.data ? line.data : strdup(""));
            sb_free(&sum);
            sb_free(&sclean);
            if (out_shows_plan) {
                *out_shows_plan = true;
            }
            emitted++;
        }
        if (show_sa && emitted < max_rows) {
            char stitle[96];
            dock_format_sa_title(running_sa, done_sa, failed_sa, stitle, sizeof(stitle));
            sbuf_t sum = {0};
            sb_append(&sum, stitle);
            if (vis_sa_count > 0) {
                const coding_subagent_info_t* first = vis_sa[0];
                sb_append(&sum, " · ");
                sb_append(&sum, first->agent_id[0] ? first->agent_id : "agent");
                if (first->role[0]) {
                    sb_printf(&sum, " [%s]", first->role);
                }
            }
            sbuf_t line = {0};
            sb_append(&line, "  ");
            sb_append(&line, th->accent_bold);
            sb_append(&line, "▸ " ANSI_RESET);
            sb_append(&line, th->accent);
            (void)sb_append_clipped_ellipsis(&line, sum.data ? sum.data : "", cols > 4 ? cols - 4 : 0);
            sb_append(&line, ANSI_RESET);
            vl_push_owned(dock_lines, line.data ? line.data : strdup(""));
            sb_free(&sum);
        }
        csilk_json_free(parsed);
        return;
    }

    /* Standard rounded dock box */
    int content_budget = max_rows - overhead;
    int plan_slots = 0;
    int sa_slots = 0;
    if (show_plan && !show_sa) {
        plan_slots = (int)plan_total < content_budget ? (int)plan_total : content_budget;
    } else if (!show_plan && show_sa) {
        sa_slots = (int)vis_sa_count < content_budget ? (int)vis_sa_count : content_budget;
    } else {
        int sa_want = (int)vis_sa_count < 4 ? (int)vis_sa_count : 4;
        int plan_want = (int)plan_total;
        if (plan_want + sa_want <= content_budget) {
            plan_slots = plan_want;
            sa_slots = sa_want;
            int slack = content_budget - (plan_slots + sa_slots);
            if (slack > 0 && (int)vis_sa_count > sa_slots) {
                int extra = (int)vis_sa_count - sa_slots;
                if (extra > slack) {
                    extra = slack;
                }
                sa_slots += extra;
            }
        } else {
            int half = content_budget / 2;
            if (half < 1) {
                half = 1;
            }
            sa_slots = (int)vis_sa_count < half ? (int)vis_sa_count : half;
            plan_slots = (int)plan_total < (content_budget - sa_slots)
                             ? (int)plan_total
                             : (content_budget - sa_slots);
            int slack = content_budget - (plan_slots + sa_slots);
            if (slack > 0 && (int)vis_sa_count > sa_slots) {
                int extra = (int)vis_sa_count - sa_slots;
                if (extra > slack) {
                    extra = slack;
                }
                sa_slots += extra;
            }
        }
    }

    if (show_plan) {
        if (out_shows_plan) {
            *out_shows_plan = true;
        }
        sbuf_t phdr = {0};
        sb_printf(&phdr, "Plan (%zu/%zu)", plan_done, plan_total);
        if (plan_expl && plan_expl[0]) {
            sbuf_t eclean = {0};
            dock_sanitize_one_line(plan_expl, &eclean);
            if (eclean.len > 0) {
                sb_append(&phdr, " · ");
                sb_append(&phdr, eclean.data);
            }
            sb_free(&eclean);
        }
        dock_push_border(dock_lines, "╭─", phdr.data ? phdr.data : "Plan", th->accent_bold, cols, th);
        sb_free(&phdr);

        if ((int)plan_total <= plan_slots) {
            for (size_t i = 0; i < plan_total; i++) {
                const csilk_json_t* it = csilk_json_array_get(plan_arr, i);
                dock_push_plan_step(dock_lines,
                                    it ? csilk_json_get_string(it, "status") : "pending",
                                    it ? csilk_json_get_string(it, "step") : "",
                                    cols,
                                    th);
            }
        } else if (plan_slots == 1) {
            const csilk_json_t* it = csilk_json_array_get(plan_arr, focus_idx);
            dock_push_plan_step(dock_lines,
                                it ? csilk_json_get_string(it, "status") : "pending",
                                it ? csilk_json_get_string(it, "step") : "",
                                cols,
                                th);
        } else if (plan_slots > 1) {
            size_t show_n = (size_t)(plan_slots - 1);
            size_t start_idx = (focus_idx > 0 && show_n >= 2) ? (focus_idx - 1) : focus_idx;
            if (start_idx + show_n > plan_total) {
                start_idx = plan_total - show_n;
            }
            for (size_t k = 0; k < show_n; k++) {
                const csilk_json_t* it = csilk_json_array_get(plan_arr, start_idx + k);
                dock_push_plan_step(dock_lines,
                                    it ? csilk_json_get_string(it, "status") : "pending",
                                    it ? csilk_json_get_string(it, "step") : "",
                                    cols,
                                    th);
            }
            char ov[64];
            size_t hidden = plan_total - show_n;
            snprintf(ov, sizeof(ov), "… +%zu more %s", hidden, hidden == 1 ? "step" : "steps");
            dock_push_overflow(dock_lines, ov, cols, th);
        }
    }

    if (show_sa) {
        char stitle[96];
        dock_format_sa_title(running_sa, done_sa, failed_sa, stitle, sizeof(stitle));
        dock_push_border(dock_lines,
                         show_plan ? "├─" : "╭─",
                         stitle,
                         running_sa > 0 ? th->accent_bold : th->border_dim,
                         cols,
                         th);

        if ((int)vis_sa_count <= sa_slots) {
            for (size_t i = 0; i < vis_sa_count; i++) {
                dock_push_subagent_row(dock_lines, vis_sa[i], cols, spinner_idx, now_sec, th);
            }
        } else if (sa_slots == 1) {
            dock_push_subagent_row(dock_lines, vis_sa[0], cols, spinner_idx, now_sec, th);
        } else if (sa_slots > 1) {
            size_t show_n = (size_t)(sa_slots - 1);
            for (size_t i = 0; i < show_n; i++) {
                dock_push_subagent_row(dock_lines, vis_sa[i], cols, spinner_idx, now_sec, th);
            }
            char ov[64];
            size_t hidden = vis_sa_count - show_n;
            snprintf(ov, sizeof(ov), "… +%zu more %s", hidden, hidden == 1 ? "subagent" : "subagents");
            dock_push_overflow(dock_lines, ov, cols, th);
        }
    }

    dock_push_border(dock_lines, "╰─", NULL, NULL, cols, th);
    csilk_json_free(parsed);
}

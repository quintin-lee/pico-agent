#include "cli/tui/coding_tui_dock_priv.h"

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
            coding_tui_dock_priv_sanitize_one_line(step ? step : "", &sclean);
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
            coding_tui_dock_priv_format_sa_title(running_sa, done_sa, failed_sa, stitle, sizeof(stitle));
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
            coding_tui_dock_priv_sanitize_one_line(plan_expl, &eclean);
            if (eclean.len > 0) {
                sb_append(&phdr, " · ");
                sb_append(&phdr, eclean.data);
            }
            sb_free(&eclean);
        }
        coding_tui_dock_priv_push_border(dock_lines, "╭─", phdr.data ? phdr.data : "Plan", th->accent_bold, cols, th);
        sb_free(&phdr);

        if ((int)plan_total <= plan_slots) {
            for (size_t i = 0; i < plan_total; i++) {
                const csilk_json_t* it = csilk_json_array_get(plan_arr, i);
                coding_tui_dock_priv_push_plan_step(dock_lines,
                                                    it ? csilk_json_get_string(it, "status") : "pending",
                                                    it ? csilk_json_get_string(it, "step") : "",
                                                    cols,
                                                    th);
            }
        } else if (plan_slots == 1) {
            const csilk_json_t* it = csilk_json_array_get(plan_arr, focus_idx);
            coding_tui_dock_priv_push_plan_step(dock_lines,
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
                coding_tui_dock_priv_push_plan_step(dock_lines,
                                                    it ? csilk_json_get_string(it, "status") : "pending",
                                                    it ? csilk_json_get_string(it, "step") : "",
                                                    cols,
                                                    th);
            }
            char ov[64];
            size_t hidden = plan_total - show_n;
            snprintf(ov, sizeof(ov), "… +%zu more %s", hidden, hidden == 1 ? "step" : "steps");
            coding_tui_dock_priv_push_overflow(dock_lines, ov, cols, th);
        }
    }

    if (show_sa) {
        char stitle[96];
        coding_tui_dock_priv_format_sa_title(running_sa, done_sa, failed_sa, stitle, sizeof(stitle));
        coding_tui_dock_priv_push_border(dock_lines,
                                         show_plan ? "├─" : "╭─",
                                         stitle,
                                         running_sa > 0 ? th->accent_bold : th->border_dim,
                                         cols,
                                         th);

        if ((int)vis_sa_count <= sa_slots) {
            for (size_t i = 0; i < vis_sa_count; i++) {
                coding_tui_dock_priv_push_subagent_row(dock_lines, vis_sa[i], cols, spinner_idx, now_sec, th);
            }
        } else if (sa_slots == 1) {
            coding_tui_dock_priv_push_subagent_row(dock_lines, vis_sa[0], cols, spinner_idx, now_sec, th);
        } else if (sa_slots > 1) {
            size_t show_n = (size_t)(sa_slots - 1);
            for (size_t i = 0; i < show_n; i++) {
                coding_tui_dock_priv_push_subagent_row(dock_lines, vis_sa[i], cols, spinner_idx, now_sec, th);
            }
            char ov[64];
            size_t hidden = vis_sa_count - show_n;
            snprintf(ov, sizeof(ov), "… +%zu more %s", hidden, hidden == 1 ? "subagent" : "subagents");
            coding_tui_dock_priv_push_overflow(dock_lines, ov, cols, th);
        }
    }

    coding_tui_dock_priv_push_border(dock_lines, "╰─", NULL, NULL, cols, th);
    csilk_json_free(parsed);
}

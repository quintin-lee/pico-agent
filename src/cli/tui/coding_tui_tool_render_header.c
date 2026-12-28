/* coding_tui_tool_render_header.c — tool entry header line rendering.
 * Split out of coding_tui_tool_render.c (icon · verb · args badge · summary). */

#include "cli/tui/coding_tui_tool_render_header_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* const k_tool_spin[10] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

int
tui_tool_render_count_lines(const char* s, size_t len)
{
    int lines = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\n') {
            lines++;
        }
    }
    if (len > 0 && s[len - 1] != '\n') {
        lines++;
    }
    return lines;
}

static const char*
verb_style_for_tool(const tui_entry_t* e, const tui_theme_t* th)
{
    if (e->is_err) {
        return th->error_bold;
    }
    switch (pico_cli_tool_category(e->title)) {
    case PICO_TOOL_CAT_EDIT:
    case PICO_TOOL_CAT_EXEC:
    case PICO_TOOL_CAT_CHECK:
        return th->accent_bold;
    case PICO_TOOL_CAT_AGENT:
    case PICO_TOOL_CAT_WEB:
        return th->info;
    default:
        return th->text_bold;
    }
}

static void
append_inline_summary_styled(sbuf_t* out, const tui_entry_t* e, const char* sum, int max_w, const tui_theme_t* th)
{
    if (!sum || !sum[0] || max_w <= 4) {
        return;
    }
    /* Shell-family exit badge: color exit 0 green, failures red, with the
     * (timed out)/(cancelled)/(truncated) flags kept muted. */
    if (e->shell_ok || (e->done && strncmp(sum, "exit ", 5) == 0)) {
        bool ok = e->shell_ok;
        const char* tail = strchr(sum, ' ');
        sb_append(out, th->muted);
        sb_append(out, " · ");
        sb_append(out, ok ? th->success : th->error_bold);
        sb_append_n(out, sum, tail ? (size_t)(tail - sum) : strlen(sum));
        sb_append(out, ANSI_RESET);
        if (tail && tail[0]) {
            sb_append(out, th->muted);
            sb_append(out, tail);
            sb_append(out, ANSI_RESET);
        }
        return;
    }
    if (strcmp(e->title, "apply_patch") == 0 && sum[0] == '+') {
        const char* sp = strchr(sum, ' ');
        if (sp && sp[1] == '-') {
            const char* sp2 = strchr(sp + 1, ' ');
            sb_append(out, th->muted);
            sb_append(out, " · ");
            sb_append(out, ANSI_RESET);
            sb_append(out, th->success);
            sb_append_n(out, sum, (size_t)(sp - sum));
            sb_append(out, ANSI_RESET " ");
            sb_append(out, th->error);
            sb_append_n(out, sp + 1, sp2 ? (size_t)(sp2 - (sp + 1)) : strlen(sp + 1));
            sb_append(out, ANSI_RESET);
            if (sp2 && sp2[0]) {
                sb_append(out, th->muted);
                sb_append(out, sp2);
                sb_append(out, ANSI_RESET);
            }
            return;
        }
    }
    sb_append(out, th->muted);
    sb_append(out, " · ");
    (void)sb_append_clipped_ellipsis(out, sum, max_w - 3);
    sb_append(out, ANSI_RESET);
}

void
tui_tool_render_header(const tui_app_t*   app,
                       vlines_t*          vl,
                       const tui_entry_t* e,
                       int                cols,
                       bool               expand,
                       const tui_theme_t* th)
{
    const char* icon = e->done ? (e->is_err ? "✗" : "●")
                               : k_tool_spin[(app ? app->spinner_idx : 0) % 10];
    const char* icon_sty = e->is_err ? th->error_bold : (e->done ? th->success : th->warning);
    const char* verb_sty = verb_style_for_tool(e, th);
    bool        bold_extra = (!e->is_err && (verb_sty == th->info));

    char        vbuf[96];
    const char* verb_raw = pico_cli_tool_display_verb(e->title, vbuf, sizeof(vbuf));
    sbuf_t      verb_clean = {0};
    tui_tr_sanitize_single_line(verb_raw, &verb_clean);
    const char* verb = (verb_clean.data && verb_clean.len > 0) ? verb_clean.data : "Tool";

    sbuf_t args_clean = {0};
    tui_tr_sanitize_single_line(e->args, &args_clean);
    const char* args = (args_clean.data && args_clean.len > 0) ? args_clean.data : "";

    sbuf_t sum_clean = {0};
    if (e->done && !e->is_err && e->text.data && e->text.len > 0) {
        tui_tr_sanitize_single_line(e->text.data, &sum_clean);
    }
    const char* inline_sum = (sum_clean.data && sum_clean.len > 0) ? sum_clean.data : "";

    char dur[36] = {0};
    char dur_raw[28] = {0};
    if (e->done && e->elapsed_ms >= 0) {
        pico_cli_format_duration_ms(e->elapsed_ms, dur_raw, sizeof(dur_raw));
    } else if (!e->done && e->started_ms > 0) {
        int64_t live = tui_monotonic_ms() - e->started_ms;
        if (live >= 500) {
            pico_cli_format_duration_ms(live, dur_raw, sizeof(dur_raw));
        }
    }
    if (dur_raw[0]) {
        snprintf(dur, sizeof(dur), " (%s)", dur_raw);
    }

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
        int verb_w = utf8_display_width(verb, strlen(verb));
        int dur_w = utf8_display_width(dur, strlen(dur));
        int fixed_w = 2 + icon_w + 1 + verb_w + dur_w;
        if (fixed_w <= cols) {
            int rem = cols - fixed_w;
            int sum_reserve = 0;
            if (inline_sum[0] && rem > 16) {
                int full_sw = 3 + utf8_display_width(inline_sum, strlen(inline_sum));
                int cap_sw = args[0] ? 34 : rem;
                sum_reserve = full_sw < cap_sw ? full_sw : cap_sw;
                if (args[0] && rem - sum_reserve < 12) {
                    sum_reserve = 0;
                }
            }
            int avail_args = rem - sum_reserve - (args[0] ? 1 : 0);

            sbuf_t line = {0};
            sb_append(&line, "  ");
            sb_append(&line, icon_sty);
            sb_append(&line, icon);
            sb_append(&line, ANSI_RESET " ");
            if (bold_extra) {
                sb_append(&line, ANSI_BOLD);
            }
            sb_append(&line, verb_sty);
            sb_append(&line, verb);
            sb_append(&line, ANSI_RESET);

            if (args[0] && avail_args > 0) {
                sb_append_n(&line, " ", 1);
                if (badge_end) {
                    size_t blen = (size_t)(badge_end - args);
                    char   bbuf[40];
                    if (blen >= sizeof(bbuf)) {
                        blen = sizeof(bbuf) - 1;
                    }
                    memcpy(bbuf, args, blen);
                    bbuf[blen] = '\0';
                    sb_append(&line, th->accent);
                    int bw = sb_append_clipped_ellipsis(&line, bbuf, avail_args);
                    sb_append(&line, ANSI_RESET);
                    if (rest[0] && avail_args - bw >= 2) {
                        sb_append_n(&line, " ", 1);
                        sb_append(&line, th->muted);
                        (void)sb_append_clipped_ellipsis(&line, rest, avail_args - bw - 1);
                        sb_append(&line, ANSI_RESET);
                    }
                } else {
                    sb_append(&line, th->muted);
                    (void)sb_append_clipped_ellipsis(&line, args, avail_args);
                    sb_append(&line, ANSI_RESET);
                }
            }
            if (sum_reserve > 0) {
                append_inline_summary_styled(&line, e, inline_sum, sum_reserve, th);
            }
            if (dur[0]) {
                sb_append(&line, th->muted);
                sb_append(&line, dur);
                sb_append(&line, ANSI_RESET);
            }
            vl_push_owned(vl, line.data ? line.data : strdup(""));
            sb_free(&verb_clean);
            sb_free(&args_clean);
            sb_free(&sum_clean);
            return;
        }
    }

    sbuf_t full = {0};
    sb_append(&full, icon_sty);
    sb_append(&full, icon);
    sb_append(&full, ANSI_RESET " ");
    if (bold_extra) {
        sb_append(&full, ANSI_BOLD);
    }
    sb_append(&full, verb_sty);
    sb_append(&full, verb);
    sb_append(&full, ANSI_RESET);
    if (args[0]) {
        sb_append_n(&full, " ", 1);
        if (badge_end) {
            sb_append(&full, th->accent);
            sb_append_n(&full, args, (size_t)(badge_end - args));
            sb_append(&full, ANSI_RESET);
            if (rest[0]) {
                sb_append_n(&full, " ", 1);
                sb_append(&full, th->muted);
                sb_append(&full, rest);
                sb_append(&full, ANSI_RESET);
            }
        } else {
            sb_append(&full, th->muted);
            sb_append(&full, args);
            sb_append(&full, ANSI_RESET);
        }
    }
    if (inline_sum[0]) {
        append_inline_summary_styled(&full, e, inline_sum, 256, th);
    }
    if (dur[0]) {
        sb_append(&full, th->muted);
        sb_append(&full, dur);
        sb_append(&full, ANSI_RESET);
    }
    vl_push_wrapped_styled_cont(vl, "  ", "    ", "", full.data ? full.data : "", cols);
    sb_free(&full);
    sb_free(&verb_clean);
    sb_free(&args_clean);
    sb_free(&sum_clean);
}
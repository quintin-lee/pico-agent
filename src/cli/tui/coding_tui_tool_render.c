#include "cli/tui/coding_tui_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* const k_tool_spin[10] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

static int
count_lines_in_slice(const char* s, size_t len)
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

static void
tui_render_tool_entry_header(const tui_app_t*   app,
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

static void
push_preview_lines(vlines_t*          vl,
                   const char*        text,
                   size_t             len,
                   bool*              used_elbow,
                   int                cols,
                   const tui_theme_t* th)
{
    const char* p = text;
    const char* end = text + len;
    while (p < end) {
        const char* nl = (const char*)memchr(p, '\n', (size_t)(end - p));
        size_t      ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        const char* pfx = (*used_elbow) ? "    │  " : "    ⎿  ";
        *used_elbow = true;
        char* tmp = (char*)malloc(ll + 1);
        if (!tmp) {
            break;
        }
        memcpy(tmp, p, ll);
        tmp[ll] = '\0';
        vl_push_wrapped_cont(vl, pfx, "    │  ", th->muted, tmp, cols);
        free(tmp);
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
}

void
tui_render_tool_entry(const tui_app_t*   app,
                      const tui_entry_t* e,
                      vlines_t*          vl,
                      int                cols,
                      bool               expand,
                      const tui_theme_t* th)
{
    tui_render_tool_entry_header(app, vl, e, cols, expand, th);
    bool used_elbow = false;

    if (e->done && e->is_err && e->text.data && e->text.len > 0 && !e->shell_ok) {
        vl_push_wrapped_cont(vl, "    ⎿  ", "       ", th->error, e->text.data, cols);
        used_elbow = true;
    }

    /* Successful shell commands stay folded to one compact hint line so the
     * transcript remains scannable; Ctrl+O reveals the full stdout. Failures
     * keep the tail preview path (and expanded mode shows everything). */
    const bool shell_collapsed = e->shell_ok && e->done && !e->is_err && e->output.len > 0;

    if (e->output.data && e->output.len > 0 &&
        (expand || e->is_err || !e->done || e->always_preview || shell_collapsed)) {
        const char* op = e->output.data;
        size_t      olen = e->output.len;
        if (shell_collapsed && !expand) {
            int  lines = count_lines_in_slice(op, olen);
            char mmsg[96];
            snprintf(mmsg,
                     sizeof(mmsg),
                     "... (%d %s hidden — Ctrl+O expand)",
                     lines,
                     lines == 1 ? "line" : "lines");
            vl_push_wrapped(vl, "    ⎿  ", th->muted, mmsg, cols);
        } else if (e->always_preview && !expand && !e->is_err && e->done) {
            int    max_head = 10;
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
                int hidden = count_lines_in_slice(op + head_end, olen - head_end);
                push_preview_lines(vl, op, head_end, &used_elbow, cols, th);
                char mmsg[96];
                snprintf(mmsg, sizeof(mmsg), "... (+%d lines, more hidden — Ctrl+O expand)", hidden);
                vl_push_wrapped(vl, "    │  ", th->muted, mmsg, cols);
            } else {
                push_preview_lines(vl, op, olen, &used_elbow, cols, th);
            }
        } else if (!expand) {
            int    max_tail = e->is_err ? 8 : 4;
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
                int hidden = count_lines_in_slice(op, tail_start);
                char mmsg[96];
                snprintf(mmsg,
                         sizeof(mmsg),
                         "... (%d earlier lines hidden — Ctrl+O expand)",
                         hidden);
                vl_push_wrapped(vl, used_elbow ? "    │  " : "    ⎿  ", th->muted, mmsg, cols);
                used_elbow = true;
            }
            push_preview_lines(vl, op + tail_start, olen - tail_start, &used_elbow, cols, th);
        } else {
            push_preview_lines(vl, op, olen, &used_elbow, cols, th);
        }
    }
}

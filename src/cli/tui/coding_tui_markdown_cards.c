#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_banner_priv.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void
tui_render_banner_card(vlines_t* vl, const tui_app_t* app, int max_cols)
{
    const tui_theme_t* th = tui_theme_for_app(app);
    int                inner = max_cols > 6 ? max_cols - 4 : 10;
    if (inner > 74) {
        inner = 74;
    }

    char title_line[160];
    snprintf(title_line, sizeof(title_line), " Welcome to pico-agent TUI ");
    int tw = utf8_display_width(title_line, strlen(title_line));
    if (tw > inner) {
        tw = inner;
    }
    sbuf_t top = {0};
    sb_append(&top, "╭─");
    int tprinted = sb_append_clipped(&top, title_line, inner);
    for (int k = tprinted; k < inner; k++) {
        sb_append(&top, "─");
    }
    sb_append(&top, "─╮");
    vl_push_wrapped(vl, "", th->accent_bold, top.data ? top.data : "╭──╮", max_cols);
    sb_free(&top);

    /* Logo block: spark strokes and stars in accent color, wordmark in bold
     * text color; centered when the card is wide enough to fit it. */
    tui_banner_push_logo(vl, th, inner);

    char model_buf[256];
    snprintf(model_buf,
             sizeof(model_buf),
             "model: %s%s%s%s%s",
             app->provider[0] ? app->provider : "default",
             app->model[0] ? "/" : "",
             app->model[0] ? app->model : "",
             app->reasoning_effort[0] ? "  effort: " : "",
             app->reasoning_effort[0] ? app->reasoning_effort : "");

    char dir_buf[PATH_MAX + 160];
    if (app->git_branch[0]) {
        char dtag[24] = {0};
        if (app->git_dirty_count > 0) {
            snprintf(dtag, sizeof(dtag), "*%d", app->git_dirty_count);
        }
        snprintf(dir_buf, sizeof(dir_buf), "dir:   %s (git:%s%s)", app->workspace_root, app->git_branch, dtag);
    } else {
        snprintf(dir_buf, sizeof(dir_buf), "dir:   %s", app->workspace_root);
    }

    char mode_buf[256];
    const char* wmode = app->enable_web_search ? ai_web_search_get_mode() : "off";
    snprintf(mode_buf,
             sizeof(mode_buf),
             "mode:  %s/%s · approval: %s · web: %s · session: %s",
             ai_sandbox_mode_to_string(app->sandbox),
             tui_sandbox_backend_label(app),
             ai_approval_policy_to_string(app->approval),
             (wmode && wmode[0]) ? wmode : "live",
             app->session_id);

    const char* rows_txt[4] = {
        model_buf,
        dir_buf,
        mode_buf,
        "tips:  Shift+Tab mode · @file · !cmd · /search · /fetch · /tools",
    };
    for (int r = 0; r < 4; r++) {
        sbuf_t ln = {0};
        sb_append(&ln, th->border);
        sb_append(&ln, "│ " ANSI_RESET);
        sb_append(&ln, r == 3 ? th->muted : th->text);
        int w = sb_append_clipped(&ln, rows_txt[r], inner);
        sb_append(&ln, ANSI_RESET);
        for (int sp = w; sp < inner; sp++) {
            sb_append_n(&ln, " ", 1);
        }
        sb_append(&ln, th->border);
        sb_append(&ln, " │" ANSI_RESET);
        vl_push_owned(vl, ln.data ? ln.data : strdup(""));
    }

    sbuf_t bot = {0};
    sb_append(&bot, "╰─");
    for (int k = 0; k < inner; k++) {
        sb_append(&bot, "─");
    }
    sb_append(&bot, "─╯");
    vl_push_wrapped(vl, "", th->border, bot.data ? bot.data : "╰──╯", max_cols);
    sb_free(&bot);
}

void
tui_render_diff_lines(vlines_t* vl, const char* title, const char* diff, int max_cols, bool expand, const tui_theme_t* th)
{
    if (!th) {
        th = tui_theme_get(NULL);
    }
    int added = 0;
    int removed = 0;
    if (diff && diff[0]) {
        const char* cp = diff;
        while (*cp) {
            const char* nl = strchr(cp, '\n');
            if (*cp == '+' && strncmp(cp, "+++", 3) != 0) {
                added++;
            } else if (*cp == '-' && strncmp(cp, "---", 3) != 0) {
                removed++;
            }
            if (!nl) {
                break;
            }
            cp = nl + 1;
        }
    }
    char hdr[224];
    snprintf(hdr,
             sizeof(hdr),
             "╭─ Diff: %s (+%d -%d)",
             title && title[0] ? title : "patch",
             added,
             removed);
    vl_push_wrapped(vl, "", th->accent_bold, hdr, max_cols);
    if (!diff || !diff[0]) {
        vl_push_wrapped(vl, "", th->border_dim, "╰─", max_cols);
        return;
    }
    int         line_count = 0;
    int         limit = expand ? 100000 : 35;
    const char* p = diff;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        if (line_count >= limit) {
            vl_push_wrapped(vl, "│ ", th->muted, "... (truncated — press Ctrl+O to expand)", max_cols);
            break;
        }
        char* line = (char*)malloc(len + 1);
        if (!line) {
            break;
        }
        memcpy(line, p, len);
        line[len] = '\0';
        const char* sty = th->muted;
        if (strncmp(line, "+++", 3) == 0 || strncmp(line, "---", 3) == 0 ||
            strncmp(line, "diff ", 5) == 0) {
            sty = th->text_bold;
        } else if (strncmp(line, "@@", 2) == 0) {
            sty = th->info;
        } else if (line[0] == '+') {
            sty = th->success;
        } else if (line[0] == '-') {
            sty = th->error;
        }
        vl_push_wrapped(vl, "│ ", sty, line, max_cols);
        free(line);
        line_count++;
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    vl_push_wrapped(vl, "", th->border_dim, "╰─", max_cols);
}

static void
tui_md_sanitize_single_line(const char* src, sbuf_t* out)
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
tui_render_plan_lines(vlines_t* vl, const char* plan_json, int max_cols, const tui_theme_t* th)
{
    if (!th) {
        th = tui_theme_get(NULL);
    }
    csilk_json_t*       parsed = (plan_json && plan_json[0]) ? csilk_json_parse(plan_json) : NULL;
    const char*         expl = (parsed && csilk_json_is_object(parsed))
                                   ? csilk_json_get_string(parsed, "explanation")
                                   : NULL;
    const csilk_json_t* arr = (parsed && csilk_json_is_object(parsed))
                                  ? csilk_json_get_array(parsed, "plan")
                                  : NULL;
    size_t total = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
    size_t done = 0;
    for (size_t i = 0; i < total; i++) {
        const csilk_json_t* it = csilk_json_array_get(arr, i);
        const char*         st = it ? csilk_json_get_string(it, "status") : NULL;
        if (st && strcmp(st, "completed") == 0) {
            done++;
        }
    }

    sbuf_t hdr = {0};
    if (total > 0) {
        sb_printf(&hdr, "╭─ Plan (%zu/%zu)", done, total);
    } else {
        sb_append(&hdr, "╭─ Plan");
    }
    if (expl && expl[0]) {
        sbuf_t expl_clean = {0};
        tui_md_sanitize_single_line(expl, &expl_clean);
        if (expl_clean.len > 0) {
            sb_append(&hdr, " · ");
            sb_append_clipped_ellipsis(&hdr, expl_clean.data, 120);
        }
        sb_free(&expl_clean);
    }
    vl_push_wrapped_cont(vl, "  ", "    ", th->accent_bold, hdr.data ? hdr.data : "╭─ Plan", max_cols);
    sb_free(&hdr);

    if (arr && csilk_json_is_array(arr)) {
        for (size_t i = 0; i < total; i++) {
            const csilk_json_t* it = csilk_json_array_get(arr, i);
            const char*         step = it ? csilk_json_get_string(it, "step") : "";
            const char*         st = it ? csilk_json_get_string(it, "status") : "pending";
            sbuf_t              sclean = {0};
            tui_md_sanitize_single_line(step ? step : "", &sclean);
            sbuf_t styled = {0};
            if (st && strcmp(st, "completed") == 0) {
                sb_append(&styled, th->muted);
                sb_append(&styled, sclean.data ? sclean.data : "");
                sb_append(&styled, ANSI_RESET);
                vl_push_wrapped_styled_cont(vl, "  │ ✔ ", "  │   ", th->success, styled.data ? styled.data : "", max_cols);
            } else if (st && strcmp(st, "in_progress") == 0) {
                sb_append(&styled, th->text_bold);
                sb_append(&styled, sclean.data ? sclean.data : "");
                sb_append(&styled, ANSI_RESET);
                vl_push_wrapped_styled_cont(vl, "  │ ▶ ", "  │   ", th->accent_bold, styled.data ? styled.data : "", max_cols);
            } else {
                sb_append(&styled, th->muted);
                sb_append(&styled, sclean.data ? sclean.data : "");
                sb_append(&styled, ANSI_RESET);
                vl_push_wrapped_styled_cont(vl, "  │ ○ ", "  │   ", th->muted, styled.data ? styled.data : "", max_cols);
            }
            sb_free(&styled);
            sb_free(&sclean);
        }
    }
    vl_push_wrapped(vl, "  ", th->border_dim, "╰─", max_cols);
    csilk_json_free(parsed);
}

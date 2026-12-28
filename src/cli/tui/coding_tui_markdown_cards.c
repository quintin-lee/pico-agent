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
    int                inner = 1;
    if (max_cols > 10) {
        inner = max_cols - 6;
    } else if (max_cols > 4) {
        inner = max_cols - 4;
    }
    if (inner > 92) {
        inner = 92;
    }

    char title_line[160];
    snprintf(title_line, sizeof(title_line), " Welcome to pico-agent TUI ");
    char sess_tag[160] = {0};
    if (app->session_id[0]) {
        snprintf(sess_tag, sizeof(sess_tag), " %s ", app->session_id);
    }
    int sess_w = sess_tag[0] ? utf8_display_width(sess_tag, strlen(sess_tag)) : 0;
    sbuf_t top = {0};
    sb_append(&top, th->accent_bold);
    sb_append(&top, "╭─");
    int tprinted = sb_append_clipped(&top, title_line, inner);
    sb_append(&top, ANSI_RESET);
    if (sess_w > 0 && tprinted + sess_w + 1 <= inner) {
        sb_append(&top, th->border_dim);
        for (int k = tprinted; k < inner - sess_w; k++) {
            sb_append(&top, "─");
        }
        sb_append(&top, ANSI_RESET);
        sb_append(&top, th->muted);
        sb_append(&top, sess_tag);
        sb_append(&top, ANSI_RESET);
    } else {
        sb_append(&top, th->border_dim);
        for (int k = tprinted; k < inner; k++) {
            sb_append(&top, "─");
        }
        sb_append(&top, ANSI_RESET);
    }
    sb_append(&top, th->accent_bold);
    sb_append(&top, "─╮" ANSI_RESET);
    /* vl_push_owned takes ownership of the buffer: never sb_free() it. */
    vl_push_owned(vl, top.data ? top.data : strdup("╭──╮"));

    char model_buf[256];
    snprintf(model_buf,
             sizeof(model_buf),
             "%s%s%s%s%s",
             app->provider[0] ? app->provider : "default",
             app->model[0] ? "/" : "",
             app->model[0] ? app->model : "",
             app->reasoning_effort[0] ? "  effort: " : "",
             app->reasoning_effort[0] ? app->reasoning_effort : "");

    char short_ws[PATH_MAX];
    tui_banner_shorten_home(app->workspace_root, short_ws, sizeof(short_ws));
    char dir_buf[PATH_MAX + 160];
    if (app->git_branch[0]) {
        char dtag[24] = {0};
        if (app->git_dirty_count > 0) {
            snprintf(dtag, sizeof(dtag), "*%d", app->git_dirty_count);
        }
        snprintf(dir_buf, sizeof(dir_buf), "%s (git:%s%s)", short_ws, app->git_branch, dtag);
    } else {
        snprintf(dir_buf, sizeof(dir_buf), "%s", short_ws);
    }

    char        mode_buf[256];
    char        mode_compact_buf[192];
    const char* wmode = app->enable_web_search ? ai_web_search_get_mode() : "off";
    const char* wmode_s = (wmode && wmode[0]) ? wmode : "live";
    const char* sbox_s = ai_sandbox_mode_to_string(app->sandbox);
    const char* back_s = tui_sandbox_backend_label(app);
    const char* appr_s = ai_approval_policy_to_string(app->approval);
    snprintf(mode_buf, sizeof(mode_buf), "%s/%s · %s · web: %s", sbox_s, back_s, appr_s, wmode_s);
    snprintf(mode_compact_buf, sizeof(mode_compact_buf), "%s/%s · web: %s", sbox_s, back_s, wmode_s);

    char perm_buf[192];
    snprintf(perm_buf, sizeof(perm_buf), "%s · session: %s", appr_s, app->session_id);

    tui_banner_info_t info = {
        .model = model_buf,
        .dir = dir_buf,
        .mode = mode_buf,
        .mode_compact = mode_compact_buf,
        .perm = perm_buf,
        .tips = "Shift+Tab · @file · !cmd · /search · /fetch · /tools",
    };
    tui_banner_push_body(vl, th, inner, &info);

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

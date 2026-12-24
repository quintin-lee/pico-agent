#include "cli/tui/coding_tui_priv.h"

#include "common/db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* const k_grp_spin[10] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

void
tui_tr_ensure_blank_sep(vlines_t* vl)
{
    if (vl && vl->count > 0 && vl->items[vl->count - 1].text &&
        vl->items[vl->count - 1].text[0] != '\0') {
        vl_push_owned(vl, strdup(""));
    }
}

void
tui_tr_sanitize_single_line(const char* src, sbuf_t* out)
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
append_tail_snippet(sbuf_t* out, const char* text, int max_lines)
{
    if (!out || !text || !text[0] || max_lines <= 0) {
        return;
    }
    size_t len = strlen(text);
    while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r' || text[len - 1] == ' ')) {
        len--;
    }
    if (len == 0) {
        return;
    }
    int    seen = 0;
    size_t start = len;
    while (start > 0) {
        start--;
        if (text[start] == '\n') {
            seen++;
            if (seen >= max_lines) {
                start++;
                break;
            }
        }
    }
    const char* p = text + start;
    const char* end = text + len;
    while (p < end) {
        const char* nl = (const char*)memchr(p, '\n', (size_t)(end - p));
        size_t      ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        while (ll > 0 && (p[ll - 1] == '\r' || p[ll - 1] == ' ')) {
            ll--;
        }
        if (ll > 0) {
            sb_append(out, "\n  ");
            sb_append_n(out, p, ll);
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
}

void
tui_format_run_checks_output(const char* result_json, sbuf_t* out)
{
    if (!out || !result_json || !result_json[0]) {
        return;
    }
    csilk_json_t* obj = csilk_json_parse(result_json);
    if (!obj || !csilk_json_is_object(obj)) {
        csilk_json_free(obj);
        return;
    }
    const csilk_json_t* arr = csilk_json_get_array(obj, "results");
    size_t              n = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* it = csilk_json_array_get(arr, i);
        if (!it || !csilk_json_is_object(it)) {
            continue;
        }
        const char* name = csilk_json_get_string(it, "name");
        bool        passed = csilk_json_as_bool(csilk_json_get(it, "passed"), false);
        bool        skipped = csilk_json_as_bool(csilk_json_get(it, "skipped"), false);
        bool        timed_out = csilk_json_as_bool(csilk_json_get(it, "timed_out"), false);
        bool        cancelled = csilk_json_as_bool(csilk_json_get(it, "cancelled"), false);
        int64_t     ec = db_get_int(it, "exit_code");
        int64_t     dur_ms = db_get_int(it, "duration_ms");
        char        dur[32] = {0};
        pico_cli_format_duration_ms(dur_ms, dur, sizeof(dur));
        if (out->len > 0) {
            sb_append_n(out, "\n", 1);
        }
        const char* nm = (name && name[0]) ? name : "check";
        if (skipped) {
            sb_printf(out, "⊘ SKIP %s", nm);
        } else if (cancelled) {
            sb_printf(out, "✗ CANCEL %s", nm);
            if (dur[0]) {
                sb_printf(out, " (%s)", dur);
            }
        } else if (timed_out) {
            sb_printf(out, "✗ TIMEOUT %s", nm);
            if (dur[0]) {
                sb_printf(out, " (%s)", dur);
            }
        } else if (passed) {
            sb_printf(out, "✓ PASS %s", nm);
            if (dur[0]) {
                sb_printf(out, " (%s)", dur);
            }
        } else {
            sb_printf(out, "✗ FAIL %s (exit %lld", nm, (long long)ec);
            if (dur[0]) {
                sb_printf(out, ", %s", dur);
            }
            sb_append_n(out, ")", 1);
        }
        if (!skipped && (!passed || timed_out)) {
            const char* err_out = csilk_json_get_string(it, "stderr");
            if (!err_out || !err_out[0]) {
                err_out = csilk_json_get_string(it, "stdout");
            }
            if (err_out && err_out[0]) {
                append_tail_snippet(out, err_out, 3);
            }
        }
    }
    csilk_json_free(obj);
}

static bool
is_explorable_entry(const tui_entry_t* e)
{
    return (e && e->kind == ENTRY_TOOL && !e->is_err &&
            pico_cli_tool_category(e->title) == PICO_TOOL_CAT_EXPLORE);
}

size_t
tui_render_try_exploration_group(tui_app_t*         app,
                                 size_t             start_idx,
                                 vlines_t*          vl,
                                 int                cols,
                                 bool               expand,
                                 bool*              agent_header_shown,
                                 int*               prev_block,
                                 const tui_theme_t* th)
{
    if (!app || !vl || expand || start_idx >= app->entry_count) {
        return 0;
    }
    if (!is_explorable_entry(&app->entries[start_idx])) {
        return 0;
    }
    size_t j = start_idx + 1;
    while (j < app->entry_count && is_explorable_entry(&app->entries[j])) {
        j++;
    }
    if (j - start_idx < 2) {
        return 0;
    }

    size_t             reads = 0, lists = 0, searches = 0, finds = 0, outlines = 0, lsps = 0, running = 0;
    int64_t            total_ms = 0;
    const tui_entry_t* active_e = NULL;
    for (size_t k = start_idx; k < j; k++) {
        tui_entry_t* ke = &app->entries[k];
        ke->render_line_start = (int)vl->count;
        if (strcmp(ke->title, "read_file") == 0) {
            reads++;
        } else if (strcmp(ke->title, "list_dir") == 0) {
            lists++;
        } else if (strcmp(ke->title, "find_files") == 0) {
            finds++;
        } else if (strcmp(ke->title, "file_outline") == 0) {
            outlines++;
        } else if (strcmp(ke->title, "lsp_query") == 0) {
            lsps++;
        } else {
            searches++;
        }
        if (!ke->done) {
            running++;
            active_e = ke;
        } else if (ke->elapsed_ms > 0) {
            total_ms += ke->elapsed_ms;
        }
    }

    char   sum[256];
    size_t pos = 0;
    pos += (size_t)snprintf(sum + pos, sizeof(sum) - pos, running > 0 ? "Exploring " : "Explored ");
    bool need_comma = false;
    const struct {
        size_t      cnt;
        const char* sg;
        const char* pl;
    } parts[6] = {
        {reads, "read", "reads"},
        {lists, "list", "lists"},
        {searches, "search", "searches"},
        {finds, "find", "finds"},
        {outlines, "outline", "outlines"},
        {lsps, "lsp", "lsp"},
    };
    for (size_t pi = 0; pi < 6 && pos < sizeof(sum); pi++) {
        if (parts[pi].cnt == 0) {
            continue;
        }
        pos += (size_t)snprintf(sum + pos,
                                sizeof(sum) - pos,
                                "%s%zu %s",
                                need_comma ? ", " : "",
                                parts[pi].cnt,
                                parts[pi].cnt == 1 ? parts[pi].sg : parts[pi].pl);
        need_comma = true;
    }
    if (running > 0 && pos < sizeof(sum)) {
        pos += (size_t)snprintf(sum + pos, sizeof(sum) - pos, "… (%zu running)", running);
    } else {
        if (total_ms > 0 && pos < sizeof(sum)) {
            char dbuf[28];
            pico_cli_format_duration_ms(total_ms, dbuf, sizeof(dbuf));
            if (dbuf[0]) {
                pos += (size_t)snprintf(sum + pos, sizeof(sum) - pos, " (%s)", dbuf);
            }
        }
        if (pos < sizeof(sum)) {
            snprintf(sum + pos, sizeof(sum) - pos, " — Ctrl+O expand");
        }
    }

    if (!*agent_header_shown) {
        tui_tr_ensure_blank_sep(vl);
        vl_push_wrapped(vl, "", th->agent, "◆ Agent", cols);
        *agent_header_shown = true;
        *prev_block = 0;
    } else if (*prev_block != 3) {
        tui_tr_ensure_blank_sep(vl);
    }

    const char* glyph = running > 0 ? k_grp_spin[app->spinner_idx % 10] : "●";
    const char* gsty = running > 0 ? th->warning : th->success;
    sbuf_t      estyled = {0};
    sb_append(&estyled, gsty);
    sb_append(&estyled, glyph);
    sb_append(&estyled, ANSI_RESET " ");
    sb_append(&estyled, th->muted);
    sb_append(&estyled, sum);
    sb_append(&estyled, ANSI_RESET);
    vl_push_wrapped_styled_cont(vl, "  ", "    ", "", estyled.data ? estyled.data : "", cols);
    sb_free(&estyled);

    if (active_e) {
        char        vbuf[96];
        const char* verb = pico_cli_tool_display_verb(active_e->title, vbuf, sizeof(vbuf));
        sbuf_t      aclean = {0};
        tui_tr_sanitize_single_line(active_e->args, &aclean);
        sbuf_t sub = {0};
        sb_append(&sub, verb);
        if (aclean.data && aclean.len > 0) {
            sb_append_n(&sub, " ", 1);
            sb_append_n(&sub, aclean.data, aclean.len);
        }
        vl_push_wrapped_cont(vl, "    ⎿  ", "       ", th->muted, sub.data ? sub.data : "", cols);
        sb_free(&aclean);
        sb_free(&sub);
    }

    *prev_block = 3;
    return j - start_idx;
}

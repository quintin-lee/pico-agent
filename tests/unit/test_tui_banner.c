#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_banner_priv.h"

#include <assert.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
strip_ansi(const char* src, char* dst, size_t cap)
{
    size_t i = 0;
    size_t o = 0;
    while (src && src[i] && o + 1 < cap) {
        if (src[i] == '\x1b' && src[i + 1] == '[') {
            i += 2;
            while (src[i] && ((unsigned char)src[i] < 0x40 || (unsigned char)src[i] > 0x7e)) {
                i++;
            }
            if (src[i]) {
                i++;
            }
            continue;
        }
        dst[o++] = src[i++];
    }
    if (cap > 0) {
        dst[o] = '\0';
    }
}

static bool
has_color_sgr(const char* s)
{
    const char* p = s;
    while (p && (p = strstr(p, "\x1b[")) != NULL) {
        p += 2;
        if (strncmp(p, "3", 1) == 0 || strncmp(p, "4", 1) == 0 || strncmp(p, "9", 1) == 0) {
            /* Exclude single-digit SGR 3 (italic) / 4 (underline). */
            if (p[1] != 'm' && p[1] != ';') {
                return true;
            }
        }
    }
    return false;
}

static bool
vlines_contain(const vlines_t* vl, const char* needle)
{
    char plain[4096];
    for (size_t i = 0; i < vl->count; i++) {
        strip_ansi(vl->items[i].text, plain, sizeof(plain));
        if (strstr(plain, needle) != NULL) {
            return true;
        }
    }
    return false;
}

static void
init_sample_app(tui_app_t* app, const char* theme_name)
{
    memset(app, 0, sizeof(*app));
    snprintf(app->theme, sizeof(app->theme), "%s", theme_name ? theme_name : "codex");
    snprintf(app->provider, sizeof(app->provider), "openai");
    snprintf(app->model, sizeof(app->model), "gpt-5");
    snprintf(app->reasoning_effort, sizeof(app->reasoning_effort), "medium");
    snprintf(app->workspace_root, sizeof(app->workspace_root), "/opt/ws/pico-agent");
    snprintf(app->git_branch, sizeof(app->git_branch), "master");
    app->git_dirty_count = 2;
    app->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    app->approval = AI_APPROVAL_ON_REQUEST;
    app->enable_web_search = true;
    snprintf(app->session_id, sizeof(app->session_id), "20261228-abc123");
}

static void
assert_uniform_width(const vlines_t* vl, int max_cols, int expected_w)
{
    char plain[4096];
    assert(vl->count > 0);
    for (size_t i = 0; i < vl->count; i++) {
        const char* raw = vl->items[i].text;
        assert(raw != NULL);
        size_t rlen = strlen(raw);
        assert(rlen >= strlen(ANSI_RESET));
        assert(strcmp(raw + rlen - strlen(ANSI_RESET), ANSI_RESET) == 0);
        strip_ansi(raw, plain, sizeof(plain));
        int w = utf8_display_width(plain, strlen(plain));
        if (expected_w > 0 && w != expected_w) {
            fprintf(stderr, "line %zu width mismatch at max_cols=%d: got %d expected %d: [%s]\n",
                    i, max_cols, w, expected_w, plain);
            abort();
        }
        assert(w <= max_cols || max_cols <= 4);
    }
}

static void
test_wide_layouts(void)
{
    const int widths[] = {80, 100, 120};
    for (size_t k = 0; k < sizeof(widths) / sizeof(widths[0]); k++) {
        int       cols = widths[k];
        tui_app_t app;
        init_sample_app(&app, "codex");
        vlines_t vl = {0};
        tui_render_banner_card(&vl, &app, cols);

        int inner = cols - 6;
        if (inner > 92) {
            inner = 92;
        }
        /* Top + 4 rounded-block rows + embedded tagline rule + 4 info + Bottom = 11 rows. */
        assert(vl.count == 11);
        assert_uniform_width(&vl, cols, inner + 4);
        assert(vlines_contain(&vl, "Welcome to pico-agent TUI"));
        assert(vlines_contain(&vl, "20261228-abc123"));
        assert(vlines_contain(&vl, "██████▄"));
        assert(vlines_contain(&vl, "autonomous coding agent"));
        assert(vlines_contain(&vl, "model: openai/gpt-5"));
        assert(vlines_contain(&vl, "dir:   /opt/ws/pico-agent (git:master*2)"));
        assert(vlines_contain(&vl, "web: live"));
        assert(vlines_contain(&vl, "on-request"));
        assert(vlines_contain(&vl, "tips:  Shift+Tab"));
        vl_free(&vl);
    }
}

static void
test_compact_and_narrow_layouts(void)
{
    tui_app_t app;
    init_sample_app(&app, "nord");

    /* Medium half-block wordmark: inner in [48, 71]. */
    vlines_t mvl = {0};
    tui_render_banner_card(&mvl, &app, 64);
    /* Top + 3 half-block rows + embedded tagline rule + 5 info + Bottom = 11 rows. */
    assert(mvl.count == 11);
    assert_uniform_width(&mvl, 64, 64 - 6 + 4);
    assert(vlines_contain(&mvl, "█▀▀█"));
    assert(vlines_contain(&mvl, "coding agent · local sandbox"));
    assert(vlines_contain(&mvl, "web: live"));
    vl_free(&mvl);

    /* Compact stacked emblem: inner in [32, 47]. */
    vlines_t vl = {0};
    tui_render_banner_card(&vl, &app, 48);
    /* Top + 2 emblem + 1 blank + 5 info + Bottom = 10 rows. */
    assert(vl.count == 10);
    assert_uniform_width(&vl, 48, 48 - 6 + 4);
    assert(vlines_contain(&vl, "▄█▄"));
    assert(vlines_contain(&vl, "▀█▀"));
    assert(vlines_contain(&vl, "pico-agent"));
    assert(vlines_contain(&vl, "web: live"));
    vl_free(&vl);

    /* Very narrow (no multi-line emblem). */
    const int narrow_cols[] = {36, 28, 16, 8};
    for (size_t k = 0; k < sizeof(narrow_cols) / sizeof(narrow_cols[0]); k++) {
        int      cols = narrow_cols[k];
        vlines_t nvl = {0};
        tui_render_banner_card(&nvl, &app, cols);
        /* Top + 5 info + Bottom = 7 rows. */
        assert(nvl.count == 7);
        int inner = (cols > 10) ? (cols - 6) : ((cols > 4) ? (cols - 4) : 1);
        assert_uniform_width(&nvl, cols, inner + 4);
        vl_free(&nvl);
    }
}

static void
test_long_fields_and_themes(void)
{
    tui_app_t app;
    init_sample_app(&app, "codex");
    memset(app.workspace_root, 'a', 180);
    app.workspace_root[180] = '\0';
    memset(app.model, 'm', 120);
    app.model[120] = '\0';
    vlines_t vl = {0};
    tui_render_banner_card(&vl, &app, 80);
    assert(vl.count == 11);
    assert_uniform_width(&vl, 80, 78);
    assert(vlines_contain(&vl, "…"));
    assert(vlines_contain(&vl, "web: live"));
    vl_free(&vl);

    /* Verify every registered theme renders cleanly and mono emits no colors. */
    size_t             tcount = 0;
    const tui_theme_t* themes = tui_theme_list(&tcount);
    assert(tcount >= 2);
    for (size_t i = 0; i < tcount; i++) {
        tui_app_t tapp;
        init_sample_app(&tapp, themes[i].name);
        vlines_t tvl = {0};
        tui_render_banner_card(&tvl, &tapp, 80);
        assert_uniform_width(&tvl, 80, 78);
        if (themes[i].is_mono) {
            for (size_t r = 0; r < tvl.count; r++) {
                assert(!has_color_sgr(tvl.items[r].text));
            }
        }
        vl_free(&tvl);
    }
}

static void
test_home_shortening(void)
{
    const char* old_home = getenv("HOME");
    char*       saved = old_home ? strdup(old_home) : NULL;
    assert(setenv("HOME", "/home/dev", 1) == 0);

    char out[128];
    tui_banner_shorten_home("/home/dev/repo", out, sizeof(out));
    assert(strcmp(out, "~/repo") == 0);
    tui_banner_shorten_home("/home/dev", out, sizeof(out));
    assert(strcmp(out, "~") == 0);
    /* Must not match sibling directory sharing the same prefix. */
    tui_banner_shorten_home("/home/dev2/repo", out, sizeof(out));
    assert(strcmp(out, "/home/dev2/repo") == 0);
    tui_banner_shorten_home("/opt/pico", out, sizeof(out));
    assert(strcmp(out, "/opt/pico") == 0);

    tui_app_t app;
    init_sample_app(&app, "codex");
    snprintf(app.workspace_root, sizeof(app.workspace_root), "/home/dev/pico-agent");
    vlines_t vl = {0};
    tui_render_banner_card(&vl, &app, 80);
    assert(vlines_contain(&vl, "dir:   ~/pico-agent (git:master*2)"));
    vl_free(&vl);

    if (saved) {
        assert(setenv("HOME", saved, 1) == 0);
        free(saved);
    } else {
        assert(unsetenv("HOME") == 0);
    }
}

static void
test_empty_fields(void)
{
    tui_app_t app;
    memset(&app, 0, sizeof(app));
    vlines_t vl = {0};
    tui_render_banner_card(&vl, &app, 80);
    assert(vl.count == 11);
    assert_uniform_width(&vl, 80, 78);
    assert(vlines_contain(&vl, "model: default"));
    vl_free(&vl);
}

int
main(void)
{
    setlocale(LC_ALL, "");
    test_wide_layouts();
    test_compact_and_narrow_layouts();
    test_long_fields_and_themes();
    test_home_shortening();
    test_empty_fields();
    printf("PASS test_tui_banner\n");
    return 0;
}

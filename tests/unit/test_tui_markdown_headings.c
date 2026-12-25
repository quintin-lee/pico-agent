#include "cli/tui/coding_tui_priv.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t
strip_ansi_copy(const char* src, char* dst, size_t cap)
{
    size_t i = 0, o = 0;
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
        if (src[i] == '\x1b' && src[i + 1] == ']') {
            i += 2;
            while (src[i]) {
                if (src[i] == '\x07') {
                    i++;
                    break;
                }
                if (src[i] == '\x1b' && src[i + 1] == '\\') {
                    i += 2;
                    break;
                }
                i++;
            }
            continue;
        }
        dst[o++] = src[i++];
    }
    if (cap > 0) dst[o] = '\0';
    return o;
}

static void
plain_lines_join(const vlines_t* vl, char* out, size_t cap)
{
    size_t o = 0;
    assert(cap > 0);
    out[0] = '\0';
    for (size_t i = 0; i < vl->count; i++) {
        char buf[8192];
        strip_ansi_copy(vl->items[i].text ? vl->items[i].text : "", buf, sizeof(buf));
        size_t n = strlen(buf);
        assert(o + n + 2 < cap);
        if (i > 0) out[o++] = '\n';
        memcpy(out + o, buf, n);
        o += n;
        out[o] = '\0';
    }
}

static bool
plain_has(const vlines_t* vl, const char* needle)
{
    char buf[8192];
    for (size_t i = 0; i < vl->count; i++) {
        strip_ansi_copy(vl->items[i].text ? vl->items[i].text : "", buf, sizeof(buf));
        if (strstr(buf, needle) != NULL) {
            return true;
        }
    }
    return false;
}

static const char*
raw_line_with_plain(const vlines_t* vl, const char* needle)
{
    char buf[8192];
    for (size_t i = 0; i < vl->count; i++) {
        strip_ansi_copy(vl->items[i].text ? vl->items[i].text : "", buf, sizeof(buf));
        if (strstr(buf, needle) != NULL) {
            return vl->items[i].text ? vl->items[i].text : "";
        }
    }
    return NULL;
}

static int
count_substr(const char* haystack, const char* needle)
{
    int    count = 0;
    size_t nlen = strlen(needle);
    if (nlen == 0) {
        return 0;
    }
    const char* p = haystack;
    while ((p = strstr(p, needle)) != NULL) {
        count++;
        p += nlen;
    }
    return count;
}

static void
test_heading_levels_and_markers(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    const char* text =
        "# Alpha\n"
        "## Beta\n"
        "### Gamma\n"
        "#### Delta\n"
        "##### Epsilon\n"
        "###### Zeta\n";
    vlines_t vl = {0};
    tui_render_assistant_markdown(&vl, text, 60, false, th);

    char joined[4096];
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strcmp(joined,
                  "  ▌ Alpha\n\n"
                  "  ▎ Beta\n\n"
                  "  ▸ Gamma\n\n"
                  "  · Delta\n\n"
                  "  · Epsilon\n\n"
                  "  · Zeta") == 0);
    assert(strstr(joined, "#") == NULL);

    const char* l1 = raw_line_with_plain(&vl, "▌ Alpha");
    assert(l1 && strstr(l1, th->accent_bold) && strstr(l1, "\x1b[4m"));
    const char* l2 = raw_line_with_plain(&vl, "▎ Beta");
    assert(l2 && strstr(l2, th->accent_bold) && !strstr(l2, "\x1b[4m"));
    const char* l3 = raw_line_with_plain(&vl, "▸ Gamma");
    assert(l3 && strstr(l3, ANSI_BOLD) && strstr(l3, th->secondary));
    const char* l4 = raw_line_with_plain(&vl, "· Delta");
    assert(l4 && strstr(l4, th->text_bold));
    const char* l5 = raw_line_with_plain(&vl, "· Epsilon");
    assert(l5 && strstr(l5, th->text) && !strstr(l5, th->text_bold));
    const char* l6 = raw_line_with_plain(&vl, "· Zeta");
    assert(l6 && strstr(l6, th->muted));
    vl_free(&vl);

    vl = (vlines_t){0};
    tui_render_assistant_markdown(&vl, "   ## Spaced Title ##   \n", 60, false, th);
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strcmp(joined, "  ▎ Spaced Title") == 0);
    vl_free(&vl);

    vl = (vlines_t){0};
    tui_render_assistant_markdown(&vl, "    # indented code\n", 60, false, th);
    assert(!plain_has(&vl, "▌"));
    assert(plain_has(&vl, "# indented code"));
    vl_free(&vl);
}

static void
test_heading_inline_markup(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    const char* text =
        "# **Bold** and *italic* and `code` and ~~gone~~ and [site](https://example.com)\n";
    vlines_t vl = {0};
    tui_render_assistant_markdown(&vl, text, 80, false, th);

    char joined[4096];
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strcmp(joined,
                  "  ▌ Bold and italic and code and gone and site (https://example.com)") == 0);
    const char* raw = raw_line_with_plain(&vl, "Bold and italic");
    assert(raw != NULL);

    char base[128];
    snprintf(base, sizeof(base), "%s\x1b[4m", th->accent_bold);
    assert(count_substr(raw, base) >= 6);
    vl_free(&vl);

    vl = (vlines_t){0};
    tui_render_assistant_markdown(&vl, "## **A** *B*\n", 60, false, th);
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strcmp(joined, "  ▎ A B") == 0);
    raw = raw_line_with_plain(&vl, "▎ A B");
    assert(raw && count_substr(raw, th->accent_bold) >= 3);
    vl_free(&vl);
}

static void
test_heading_spacing(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    char joined[4096];

    vlines_t vl = {0};
    tui_render_assistant_markdown(&vl, "# Title\nBody\n", 60, false, th);
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strcmp(joined, "  ▌ Title\n\n  Body") == 0);
    vl_free(&vl);

    vl = (vlines_t){0};
    tui_render_assistant_markdown(&vl, "Intro\n## Section\nBody\n", 60, false, th);
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strcmp(joined, "  Intro\n\n  ▎ Section\n\n  Body") == 0);
    vl_free(&vl);

    vl = (vlines_t){0};
    tui_render_assistant_markdown(&vl, "Intro\n\n\n## Section\n\nBody\n", 60, false, th);
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strcmp(joined, "  Intro\n\n  ▎ Section\n\n  Body") == 0);
    vl_free(&vl);

    vl = (vlines_t){0};
    tui_render_assistant_markdown(&vl, "# A\n## B\n", 60, false, th);
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strcmp(joined, "  ▌ A\n\n  ▎ B") == 0);
    vl_free(&vl);

    vl = (vlines_t){0};
    tui_render_assistant_markdown(&vl, "\n\n# Start\n", 60, false, th);
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strcmp(joined, "  ▌ Start") == 0);
    vl_free(&vl);
}

static void
test_non_heading_fallbacks(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    const char* cases[] = {"#tag\n", "####### too many\n", "##\n", "##   \n"};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        vlines_t vl = {0};
        tui_render_assistant_markdown(&vl, cases[i], 60, false, th);
        assert(!plain_has(&vl, "▌") && !plain_has(&vl, "▎") && !plain_has(&vl, "▸"));
        assert(plain_has(&vl, "#"));
        vl_free(&vl);
    }

    vlines_t vl = {0};
    const char* fenced =
        "```md\n"
        "# Inside code\n"
        "## Also inside\n"
        "```\n";
    tui_render_assistant_markdown(&vl, fenced, 60, false, th);
    assert(plain_has(&vl, "# Inside code"));
    assert(plain_has(&vl, "## Also inside"));
    assert(!plain_has(&vl, "▌") && !plain_has(&vl, "▎"));
    vl_free(&vl);
}

static void
test_heading_wrapping(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    const char* title =
        "This heading is quite long and should wrap with a four-space continuation indent on narrow terminals";
    char text[512];
    snprintf(text, sizeof(text), "## %s\n", title);

    vlines_t vl = {0};
    tui_render_assistant_markdown(&vl, text, 30, false, th);
    assert(vl.count > 1);

    char rebuilt[1024] = {0};
    size_t used = 0;
    for (size_t i = 0; i < vl.count; i++) {
        char buf[4096];
        strip_ansi_copy(vl.items[i].text ? vl.items[i].text : "", buf, sizeof(buf));
        assert(utf8_display_width(buf, strlen(buf)) <= 30);
        size_t skip;
        if (i == 0) {
            assert(strncmp(buf, "  ▎ ", strlen("  ▎ ")) == 0);
            skip = strlen("  ▎ ");
        } else {
            assert(strncmp(buf, "    ", 4) == 0);
            assert(strncmp(buf, "  ▎ ", strlen("  ▎ ")) != 0);
            skip = 4;
        }
        const char* seg = buf + skip;
        size_t n = strlen(seg);
        assert(used + n < sizeof(rebuilt));
        memcpy(rebuilt + used, seg, n);
        used += n;
        rebuilt[used] = '\0';
        assert(vl.items[i].text && strstr(vl.items[i].text, th->accent_bold) != NULL);
    }
    assert(strcmp(rebuilt, title) == 0);
    vl_free(&vl);

    vl = (vlines_t){0};
    const char* styled =
        "## **Bold** heading that also needs to wrap cleanly with inline styling preserved\n";
    tui_render_assistant_markdown(&vl, styled, 28, false, th);
    assert(vl.count > 1);
    for (size_t i = 0; i < vl.count; i++) {
        char buf[4096];
        strip_ansi_copy(vl.items[i].text ? vl.items[i].text : "", buf, sizeof(buf));
        assert(utf8_display_width(buf, strlen(buf)) <= 28);
        if (i > 0) {
            assert(strncmp(buf, "    ", 4) == 0);
        }
    }
    vl_free(&vl);
}

int
main(void)
{
    test_heading_levels_and_markers();
    test_heading_inline_markup();
    test_heading_spacing();
    test_non_heading_fallbacks();
    test_heading_wrapping();
    printf("ALL test_tui_markdown_headings assertions PASSED\n");
    return 0;
}

#include "cli/tui/coding_tui_priv.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t
strip_ansi_osc_copy(const char* src, char* dst, size_t cap)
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
        strip_ansi_osc_copy(vl->items[i].text ? vl->items[i].text : "", buf, sizeof(buf));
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
        strip_ansi_osc_copy(vl->items[i].text ? vl->items[i].text : "", buf, sizeof(buf));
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
        strip_ansi_osc_copy(vl->items[i].text ? vl->items[i].text : "", buf, sizeof(buf));
        if (strstr(buf, needle) != NULL) {
            return vl->items[i].text ? vl->items[i].text : "";
        }
    }
    return NULL;
}

static void
assert_lines_fit(const vlines_t* vl, int max_cols)
{
    char buf[8192];
    for (size_t i = 0; i < vl->count; i++) {
        strip_ansi_osc_copy(vl->items[i].text ? vl->items[i].text : "", buf, sizeof(buf));
        assert(utf8_display_width(buf, strlen(buf)) <= max_cols);
    }
}

static void
test_inline_styles_and_escapes(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    const char* src =
        "**bold** __strong__ *em* _em_ ***both*** ___both___ ~~del~~ "
        "\\*literal\\* snake_case_name `code **not bold**` **bold *nested* text**";
    vlines_t vl = {0};
    tui_render_assistant_markdown(&vl, src, 120, false, th);
    char joined[4096];
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strcmp(joined,
                  "  bold strong em em both both del *literal* snake_case_name "
                  "code **not bold** bold nested text") == 0);

    const char* raw = raw_line_with_plain(&vl, "snake_case_name");
    assert(raw != NULL);
    assert(strstr(raw, ANSI_BOLD) != NULL);
    assert(strstr(raw, "\x1b[3m") != NULL);
    assert(strstr(raw, "\x1b[9m") != NULL);
    assert(strstr(raw, th->code_key) != NULL);
    vl_free(&vl);
}

static void
test_links_autolinks_and_images(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    const char* src =
        "[**Open**AI](https://openai.com) and <https://example.com/a> and "
        "See https://example.com/x?a=1. Also [bad](javascript:alert(1)) "
        "![diagram](https://example.com/a.png) ![](https://example.com/empty.png)";
    vlines_t vl = {0};
    tui_render_assistant_markdown(&vl, src, 300, false, th);
    char joined[4096];
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strcmp(joined,
                  "  OpenAI (https://openai.com) and https://example.com/a and "
                  "See https://example.com/x?a=1. Also bad (javascript:alert(1)) "
                  "[image: diagram] (https://example.com/a.png) [image] "
                  "(https://example.com/empty.png)") == 0);

    const char* link = raw_line_with_plain(&vl, "OpenAI");
    assert(link && strstr(link, "\x1b]8;;https://openai.com\x1b\\") != NULL);
    assert(link && strstr(link, "\x1b]8;;\x1b\\") != NULL);
    assert(link && strstr(link, th->accent_bold) != NULL);
    assert(link && strstr(link, ANSI_BOLD) != NULL);

    const char* auto_link = raw_line_with_plain(&vl, "example.com/a");
    assert(auto_link && strstr(auto_link, "\x1b]8;;https://example.com/a\x1b\\") != NULL);
    const char* bare = raw_line_with_plain(&vl, "x?a=1");
    assert(bare && strstr(bare, "\x1b]8;;https://example.com/x?a=1\x1b\\") != NULL);
    assert(bare && strstr(bare, "\x1b]8;;https://example.com/x?a=1.\x1b\\") == NULL);
    const char* bad = raw_line_with_plain(&vl, "javascript:alert(1)");
    assert(bad && strstr(bad, "\x1b]8;;javascript") == NULL);
    const char* image = raw_line_with_plain(&vl, "[image: diagram]");
    assert(image && strstr(image, "https://example.com/a.png") != NULL);
    vl_free(&vl);
}

static void
test_lists_nested_ordered_and_tasks(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    const char* src =
        "- one\n"
        "  - two\n"
        "    - three\n"
        "+ plus\n"
        "* star\n"
        "1. first\n"
        "2) second\n"
        "- [ ] todo\n"
        "- [x] done\n"
        "* [X] also\n";
    vlines_t vl = {0};
    tui_render_assistant_markdown(&vl, src, 60, false, th);
    char joined[4096];
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strcmp(joined,
                  "  • one\n"
                  "    • two\n"
                  "      • three\n"
                  "  • plus\n"
                  "  • star\n"
                  "  1. first\n"
                  "  2) second\n"
                  "  ☐ todo\n"
                  "  ☑ done\n"
                  "  ☑ also") == 0);

    const char* todo = raw_line_with_plain(&vl, "todo");
    assert(todo && strstr(todo, th->muted) != NULL && strstr(todo, "☐") != NULL);
    const char* done = raw_line_with_plain(&vl, "done");
    assert(done && strstr(done, th->success) != NULL && strstr(done, "☑") != NULL);
    vl_free(&vl);
}

static void
test_list_continuation_and_loose_list(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    const char* src =
        "- item first line\n"
        "  continued here with **bold**\n"
        "\n"
        "- second item\n"
        "\n"
        "After list\n"
        "## Heading\n";
    vlines_t vl = {0};
    tui_render_assistant_markdown(&vl, src, 60, false, th);
    char joined[4096];
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strstr(joined, "  • item first line") != NULL);
    assert(strstr(joined, "    continued here with bold") != NULL);
    assert(strstr(joined, "  • second item") != NULL);
    assert(strstr(joined, "  After list") != NULL);
    assert(strstr(joined, "  ▎ Heading") != NULL);
    assert(strstr(joined, "• After") == NULL);
    assert(strstr(joined, "• Heading") == NULL);
    vl_free(&vl);

    vl = (vlines_t){0};
    const char* wrap_src =
        "- alpha beta gamma delta epsilon zeta\n"
        "  - nested one two three four five six\n";
    tui_render_assistant_markdown(&vl, wrap_src, 22, false, th);
    assert(vl.count >= 4);
    assert_lines_fit(&vl, 22);
    char rebuilt[1024] = {0};
    size_t used = 0;
    for (size_t i = 0; i < vl.count; i++) {
        char buf[1024];
        strip_ansi_osc_copy(vl.items[i].text ? vl.items[i].text : "", buf, sizeof(buf));
        if (i == 0) {
            assert(strncmp(buf, "  • ", strlen("  • ")) == 0);
        } else if (strncmp(buf, "      ", 6) == 0 ||
                   strncmp(buf, "    • ", strlen("    • ")) == 0) {
            /* nested bullet or its continuation */
        } else {
            assert(strncmp(buf, "    ", 4) == 0);
            assert(strstr(buf, "•") == NULL);
        }
        if (i == 0 || strncmp(buf, "    ", 4) == 0) {
            const char* seg = buf + 4;
            size_t n = strlen(seg);
            if (used + n < sizeof(rebuilt)) {
                memcpy(rebuilt + used, seg, n);
                used += n;
                rebuilt[used] = '\0';
            }
        }
    }
    assert(strstr(rebuilt, "alpha beta") != NULL);
    vl_free(&vl);
}

static void
test_blockquotes_multiline_nested_and_styling(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    const char* src =
        "> first **bold** [link](https://example.com)\n"
        "> second line\n"
        "> > nested quote\n"
        ">> nested two\n"
        ">\n"
        "After quote\n";
    vlines_t vl = {0};
    tui_render_assistant_markdown(&vl, src, 120, false, th);
    char joined[4096];
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strncmp(joined, "  ▎ first bold link (https://example.com)", 41) == 0);
    assert(strstr(joined, "\n  ▎ second line\n") != NULL);
    assert(strstr(joined, "\n  ▎ ▎ nested quote\n") != NULL);
    assert(strstr(joined, "\n  ▎ ▎ nested two\n") != NULL);
    assert(strstr(joined, "\n  ▎\n") != NULL);
    assert(strstr(joined, "\n  After quote") != NULL);

    const char* first = raw_line_with_plain(&vl, "first bold");
    assert(first && strstr(first, th->border_dim) != NULL);
    assert(first && strstr(first, "\x1b[3m") != NULL);
    assert(first && strstr(first, "\x1b]8;;https://example.com\x1b\\") != NULL);
    vl_free(&vl);

    vl = (vlines_t){0};
    const char* wrap_src = "> alpha beta gamma delta epsilon zeta eta theta\n"
                           "> > nested alpha beta gamma delta epsilon zeta\n";
    tui_render_assistant_markdown(&vl, wrap_src, 24, false, th);
    assert(vl.count >= 4);
    assert_lines_fit(&vl, 24);
    for (size_t i = 0; i < vl.count; i++) {
        char buf[1024];
        strip_ansi_osc_copy(vl.items[i].text ? vl.items[i].text : "", buf, sizeof(buf));
        if (strstr(buf, "nested")) {
            assert(strncmp(buf, "  ▎ ▎ ", strlen("  ▎ ▎ ")) == 0);
        } else if (!strstr(buf, "▎")) {
            assert(strncmp(buf, "    ", 4) == 0 || strncmp(buf, "        ", 8) == 0);
        }
    }
    vl_free(&vl);
}

static void
test_tables_alignment_styling_and_wrapping(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    const char* src =
        "| Name | Qty | Price |\n"
        "| :--- | :---: | ---: |\n"
        "| Apple | 2 | 1.50 |\n"
        "| Pear | 10 | 2.00 |\n";
    vlines_t vl = {0};
    tui_render_assistant_markdown(&vl, src, 80, false, th);
    char joined[4096];
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strcmp(joined,
                  "  Name  │ Qty │ Price\n"
                  "  ──────┼─────┼──────\n"
                  "  Apple │  2  │  1.50\n"
                  "  Pear  │  10 │  2.00") == 0);
    const char* sep = raw_line_with_plain(&vl, "┼");
    assert(sep && strstr(sep, th->border_dim) != NULL);
    const char* header = raw_line_with_plain(&vl, "Name");
    assert(header && strstr(header, th->accent_bold) != NULL);
    vl_free(&vl);

    vl = (vlines_t){0};
    const char* styled =
        "| **Feature** | `code` |\n"
        "|---|---|\n"
        "| [docs](https://example.com) | ~~old~~ |\n";
    tui_render_assistant_markdown(&vl, styled, 100, false, th);
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(plain_has(&vl, "Feature"));
    assert(plain_has(&vl, "code"));
    assert(strstr(joined, "docs (https://example.com)") != NULL);
    assert(plain_has(&vl, "old"));
    assert(strstr(joined, "**") == NULL && strstr(joined, "`") == NULL);
    const char* docs = raw_line_with_plain(&vl, "docs");
    assert(docs && strstr(docs, "\x1b]8;;https://example.com\x1b\\") != NULL);
    const char* header_raw = raw_line_with_plain(&vl, "Feature");
    assert(header_raw && strstr(header_raw, th->code_key) != NULL);
    assert(header_raw && strstr(header_raw, th->accent_bold) != NULL);
    vl_free(&vl);

    vl = (vlines_t){0};
    const char* wrapped =
        "| A | B |\n"
        "|---|---|\n"
        "| one two three four | x |\n";
    tui_render_assistant_markdown(&vl, wrapped, 18, false, th);
    assert_lines_fit(&vl, 18);
    assert(vl.count >= 4);
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strstr(joined, "one two") != NULL);
    assert(strstr(joined, "three four") != NULL);
    assert(strstr(joined, "│ x") != NULL);
    vl_free(&vl);

    vl = (vlines_t){0};
    const char* narrow =
        "| A | B | C |\n"
        "|---|---|---|\n"
        "| abcdef | gh | ijkl |\n";
    tui_render_assistant_markdown(&vl, narrow, 10, false, th);
    plain_lines_join(&vl, joined, sizeof(joined));
    assert(strstr(joined, "  A │ B │ C") != NULL);
    assert(strstr(joined, "  a │ g │ i") != NULL);
    assert(strstr(joined, "  f │") != NULL);
    vl_free(&vl);
}

static void
test_osc8_crosses_wrapped_lines(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    const char* src = "[alpha beta gamma delta](https://example.com/long-target) end\n";
    vlines_t vl = {0};
    tui_render_assistant_markdown(&vl, src, 20, false, th);
    assert(vl.count >= 3);
    assert_lines_fit(&vl, 20);

    int link_lines = 0;
    for (size_t i = 0; i < vl.count; i++) {
        char buf[1024];
        strip_ansi_osc_copy(vl.items[i].text ? vl.items[i].text : "", buf, sizeof(buf));
        const char* raw = vl.items[i].text ? vl.items[i].text : "";
        bool has_open = strstr(raw, "\x1b]8;;https://example.com/long-target\x1b\\") != NULL;
        bool has_close = strstr(raw, "\x1b]8;;\x1b\\") != NULL;
        if (has_open || strstr(buf, "elta")) {
            assert(has_open);
            assert(has_close);
            link_lines++;
        }
    }
    assert(link_lines >= 2);
    const char* end = raw_line_with_plain(&vl, "end");
    assert(end && strstr(end, "example.com/long-target") == NULL);
    vl_free(&vl);
}

int
main(void)
{
    test_inline_styles_and_escapes();
    test_links_autolinks_and_images();
    test_lists_nested_ordered_and_tasks();
    test_list_continuation_and_loose_list();
    test_blockquotes_multiline_nested_and_styling();
    test_tables_alignment_styling_and_wrapping();
    test_osc8_crosses_wrapped_lines();
    printf("ALL test_tui_markdown_enhance assertions PASSED\n");
    return 0;
}

#include "cli/tui/coding_tui_markdown_priv.h"

#include <stdlib.h>
#include <string.h>

int
coding_tui_markdown_priv_parse_heading(const char* line,
                                       size_t      len,
                                       size_t*     out_title_off,
                                       size_t*     out_title_len)
{
    if (!line || !out_title_off || !out_title_len) {
        return 0;
    }
    size_t i = 0;
    while (i < len && i < 3 && line[i] == ' ') {
        i++;
    }
    size_t hashes = 0;
    while (i < len && line[i] == '#') {
        i++;
        hashes++;
    }
    if (hashes == 0 || hashes > 6 || i >= len) {
        return 0;
    }
    if (line[i] != ' ' && line[i] != '\t') {
        return 0;
    }
    while (i < len && (line[i] == ' ' || line[i] == '\t')) {
        i++;
    }
    size_t end = len;
    while (end > i && (line[end - 1] == ' ' || line[end - 1] == '\t' || line[end - 1] == '\r')) {
        end--;
    }
    if (end > i && line[end - 1] == '#') {
        size_t hs = end;
        while (hs > i && line[hs - 1] == '#') {
            hs--;
        }
        if (hs == i) {
            end = i;
        } else if (line[hs - 1] == ' ' || line[hs - 1] == '\t') {
            end = hs;
            while (end > i && (line[end - 1] == ' ' || line[end - 1] == '\t')) {
                end--;
            }
        }
    }
    if (end <= i) {
        return 0;
    }
    *out_title_off = i;
    *out_title_len = end - i;
    return (int)hashes;
}

void
coding_tui_markdown_priv_render_heading(vlines_t*          vl,
                                        const char*        line,
                                        int                level,
                                        size_t             title_off,
                                        size_t             title_len,
                                        int                max_cols,
                                        const tui_theme_t* th)
{
    static const char* const k_prefixes[6] = {
        "  ▌ ",
        "  ▎ ",
        "  ▸ ",
        "  · ",
        "  · ",
        "  · ",
    };
    if (!vl || !line || level < 1 || level > 6 || title_len == 0) {
        return;
    }
    if (!th) {
        th = tui_theme_get(NULL);
    }
    sbuf_t base = {0};
    switch (level) {
        case 1:
            sb_append(&base, th->accent_bold);
            if (!th->is_mono) {
                sb_append(&base, "\x1b[4m");
            }
            break;
        case 2:
            sb_append(&base, th->accent_bold);
            break;
        case 3:
            sb_append(&base, ANSI_BOLD);
            sb_append(&base, th->secondary);
            break;
        case 4:
            sb_append(&base, th->text_bold);
            break;
        case 5:
            sb_append(&base, th->text);
            break;
        default:
            sb_append(&base, th->muted);
            break;
    }

    char* title = (char*)malloc(title_len + 1);
    if (!title) {
        sb_free(&base);
        return;
    }
    memcpy(title, line + title_off, title_len);
    title[title_len] = '\0';

    sbuf_t styled = {0};
    coding_tui_markdown_priv_format_inline(title, &styled, th, base.data ? base.data : "");
    vl_push_wrapped_styled_cont(vl,
                                k_prefixes[level - 1],
                                "    ",
                                base.data ? base.data : "",
                                styled.data ? styled.data : "",
                                max_cols);
    sb_free(&styled);
    free(title);
    sb_free(&base);
}

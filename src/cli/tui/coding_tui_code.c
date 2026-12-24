#include "cli/tui/coding_tui_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char*
code_normalize_lang(const char* raw, char* buf, size_t cap)
{
    if (!raw) raw = "";
    while (*raw && isspace((unsigned char)*raw)) raw++;
    size_t n = 0;
    while (*raw && !isspace((unsigned char)*raw) && n + 1 < cap) {
        buf[n++] = (char)tolower((unsigned char)*raw++);
    }
    buf[n] = '\0';
    if (n == 0) return "code";
    struct {
        const char* alias;
        const char* canonical;
    } map[] = {
        {"js", "javascript"}, {"jsx", "javascript"}, {"node", "javascript"},
        {"ts", "typescript"}, {"tsx", "typescript"}, {"py", "python"},
        {"python3", "python"}, {"sh", "bash"}, {"shell", "bash"}, {"zsh", "bash"},
        {"yml", "yaml"}, {"md", "markdown"}, {"c++", "cpp"}, {"cc", "cpp"},
        {"cxx", "cpp"}, {"cs", "csharp"}, {"c#", "csharp"}, {"rs", "rust"},
        {"rb", "ruby"}, {"pl", "perl"}, {"kt", "kotlin"}, {"kts", "kotlin"},
        {"postgres", "sql"}, {"postgresql", "sql"}, {"mysql", "sql"},
        {"htm", "html"}, {"svg", "xml"}, {"objc", "objective-c"},
        {"plaintext", "text"}, {"txt", "text"}, {"patch", "diff"},
        {"console", "bash"}, {"ps1", "powershell"}, {"pwsh", "powershell"},
        {"scss", "scss"}, {"less", "less"}, {"sqlite", "sql"},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (strcmp(buf, map[i].alias) == 0) return map[i].canonical;
    }
    return buf;
}

static size_t
code_count_lines(const char* src, size_t len)
{
    if (!src || len == 0) return 0;
    size_t count = 0;
    size_t pos = 0;
    while (pos < len) {
        count++;
        const char* nl = memchr(src + pos, '\n', len - pos);
        if (!nl) break;
        pos = (size_t)(nl - src) + 1;
    }
    return count;
}

static void
code_make_prefixes(size_t line_no, size_t total, int max_cols, char* first, size_t first_cap,
                   char* cont, size_t cont_cap)
{
    if (max_cols < 24) {
        snprintf(first, first_cap, "  │ ");
        snprintf(cont, cont_cap, "  │ ");
        return;
    }
    size_t digits = 1;
    for (size_t v = total > 0 ? total : 1; v >= 10; v /= 10) digits++;
    if (digits < 2) digits = 2;
    if (digits > 4) digits = 4;
    snprintf(first, first_cap, "  │ %*zu │ ", (int)digits, line_no);
    char spaces[16];
    size_t sp = 0;
    for (size_t i = 0; i < digits && sp + 1 < sizeof(spaces); i++) spaces[sp++] = ' ';
    spaces[sp] = '\0';
    snprintf(cont, cont_cap, "  │ %s │ ", spaces);
}

void
tui_code_render_block(vlines_t* vl, const char* src, size_t len, const char* lang_raw,
                      bool complete, int max_cols, const tui_theme_t* th)
{
    if (!vl || !th) return;
    if (!src) {
        src = "";
        len = 0;
    }
    char lang_buf[32];
    const char* lang = code_normalize_lang(lang_raw, lang_buf, sizeof(lang_buf));
    size_t total = code_count_lines(src, len);

    char hdr[128];
    if (!complete) {
        snprintf(hdr, sizeof(hdr), "╭─ %.24s · streaming · %zu %s", lang, total,
                 total == 1 ? "line" : "lines");
    } else {
        snprintf(hdr, sizeof(hdr), "╭─ %.24s · %zu %s", lang, total,
                 total == 1 ? "line" : "lines");
    }
    vl_push_wrapped(vl, "  ", th->border_dim, hdr, max_cols);

    size_t pos = 0;
    size_t line_no = 1;
    while (pos < len) {
        const char* nl = memchr(src + pos, '\n', len - pos);
        size_t ll = nl ? (size_t)(nl - (src + pos)) : len - pos;
        if (ll > 0 && src[pos + ll - 1] == '\r') ll--;
        char* line = (char*)malloc(ll + 1);
        if (!line) break;
        memcpy(line, src + pos, ll);
        line[ll] = '\0';
        sbuf_t styled = {0};
        tui_code_format_line(line, ll, lang, &styled, th);
        char first[40], cont[40];
        code_make_prefixes(line_no, total, max_cols, first, sizeof(first), cont, sizeof(cont));
        vl_push_wrapped_styled_cont(vl, first, cont, th->border_dim,
                                    styled.data ? styled.data : "", max_cols);
        sb_free(&styled);
        free(line);
        line_no++;
        if (!nl) break;
        pos = (size_t)(nl - src) + 1;
    }

    if (complete) {
        vl_push_wrapped(vl, "  ", th->border_dim, "╰─", max_cols);
    }
}

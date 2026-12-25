#include "services/ai/coding/context/coding_outline_c_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static bool
is_c_keyword_not_fn(const char* name)
{
    static const char* const k_kw[] = {
        "if", "else", "for", "while", "switch", "do", "return", "sizeof",
        "alignof", "typeof", "case", "goto", "struct", "union", "enum",
        "typedef", "extern", "static", "const", "volatile", "inline",
        "__attribute__", "defined", NULL
    };
    for (int i = 0; k_kw[i]; i++) {
        if (strcmp(name, k_kw[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool
c_func_body_follows(const coding_outline_lines_t* fl, size_t start_idx, size_t* out_brace_line)
{
    int    parens = 0;
    bool   saw_paren = false;
    size_t limit = start_idx + 12;
    if (limit > fl->count) {
        limit = fl->count;
    }
    for (size_t i = start_idx; i < limit; i++) {
        const char* p = fl->lines[i];
        bool        in_str = false;
        char        q = 0;
        for (; *p; p++) {
            if (in_str) {
                if (*p == '\\' && p[1]) {
                    p++;
                    continue;
                }
                if (*p == q) {
                    in_str = false;
                }
                continue;
            }
            if (*p == '/' && p[1] == '/') {
                break;
            }
            if (*p == '"' || *p == '\'') {
                in_str = true;
                q = *p;
                continue;
            }
            if (*p == '(') {
                parens++;
                saw_paren = true;
            } else if (*p == ')') {
                parens--;
                if (parens < 0) {
                    return false;
                }
            } else if (saw_paren && parens == 0) {
                if (*p == '{') {
                    if (out_brace_line) {
                        *out_brace_line = i;
                    }
                    return true;
                }
                if (*p == ';') {
                    return false;
                }
                if (*p == '=') {
                    return false;
                }
            }
        }
    }
    return false;
}

static bool
try_extract_c_func(const coding_outline_lines_t* fl, size_t idx, char* out_name, size_t name_cap)
{
    const char* line = fl->lines[idx];
    if (!line[0] || isspace((unsigned char)line[0]) || line[0] == '#' || line[0] == '/' ||
        line[0] == '*' || line[0] == '}') {
        return false;
    }
    if (strstr(line, "typedef ") == line) {
        return false;
    }
    const char* paren = strchr(line, '(');
    if (!paren || paren == line) {
        return false;
    }
    const char* end = paren;
    while (end > line && isspace((unsigned char)end[-1])) {
        end--;
    }
    const char* start = end;
    while (start > line &&
           (coding_outline_is_ident_char((unsigned char)start[-1]) || start[-1] == ':')) {
        start--;
    }
    if (start == end || isdigit((unsigned char)*start)) {
        return false;
    }
    /* Copy identifier (handle C++ Class::method) */
    size_t len = (size_t)(end - start);
    if (len >= name_cap) {
        len = name_cap - 1;
    }
    memcpy(out_name, start, len);
    out_name[len] = '\0';
    if (is_c_keyword_not_fn(out_name)) {
        return false;
    }
    if (strchr(line, '=') != NULL && strchr(line, '=') < paren) {
        return false;
    }
    /* Avoid macro definitions/invocations ending in ';' */
    return c_func_body_follows(fl, idx, NULL);
}

void
coding_outline_priv_scan_c_like(const coding_outline_lines_t* fl, coding_outline_vec_t* out)
{
    coding_outline_lex_t st = {0};
    int                  depth = 0;
    int                  pending_idx = -1;
    int                  pending_target_depth = 0;
    bool                 in_typedef_block = false;
    int                  typedef_idx = -1;

    for (size_t i = 0; i < fl->count; i++) {
        const char* raw = fl->lines[i];
        const char* p = coding_outline_skip_ws(raw);
        int         line_no = (int)(i + 1);
        int         delta = 0;
        bool        saw_open = false;
        bool        saw_close = false;
        bool        was_in_comment = st.in_block_comment;

        coding_outline_update_brace_delta(raw, &st, &delta, &saw_open, &saw_close, true);
        int next_depth = depth + delta;
        if (next_depth < 0) {
            next_depth = 0;
        }

        if (!was_in_comment && depth == 0 && p && p[0]) {
            /* Section comment banner: ---- Title ---- */
            if (p[0] == '/' && p[1] == '*' && (strstr(p, "---") || strstr(p, "==="))) {
                const char* t = p + 2;
                while (*t && (*t == ' ' || *t == '\t' || *t == '-' || *t == '=' || *t == '*')) {
                    t++;
                }
                char   title[96];
                size_t tn = 0;
                while (*t && !(*t == '*' && t[1] == '/') && tn + 1 < sizeof(title)) {
                    title[tn++] = *t++;
                }
                while (tn > 0 && (title[tn - 1] == ' ' || title[tn - 1] == '\t' ||
                                  title[tn - 1] == '-' || title[tn - 1] == '=')) {
                    tn--;
                }
                title[tn] = '\0';
                if (tn >= 3) {
                    coding_outline_vec_push(out, "section", title, line_no, line_no, 0);
                }
            } else if (coding_outline_word_match(p, "typedef")) {
                const char* q = coding_outline_skip_ws(p + 7);
                const char* kind = "typedef";
                if (coding_outline_word_match(q, "struct")) {
                    kind = "struct";
                    q = coding_outline_skip_ws(q + 6);
                } else if (coding_outline_word_match(q, "enum")) {
                    kind = "enum";
                    q = coding_outline_skip_ws(q + 4);
                } else if (coding_outline_word_match(q, "union")) {
                    kind = "union";
                    q = coding_outline_skip_ws(q + 5);
                }
                if (saw_open && next_depth > 0) {
                    char name[128] = {0};
                    if (*q && *q != '{' && coding_outline_is_ident_char((unsigned char)*q)) {
                        coding_outline_read_ident(q, name, sizeof(name));
                    } else {
                        snprintf(name, sizeof(name), "<anonymous>");
                    }
                    typedef_idx = coding_outline_vec_push(out, kind, name, line_no, line_no, 0);
                    in_typedef_block = (typedef_idx >= 0);
                } else if (strcmp(kind, "typedef") != 0 && *q &&
                           coding_outline_is_ident_char((unsigned char)*q)) {
                    char name[128] = {0};
                    coding_outline_read_ident(q, name, sizeof(name));
                    coding_outline_vec_push(out, kind, name, line_no, line_no, 0);
                }
            } else if (coding_outline_word_match(p, "struct") ||
                       coding_outline_word_match(p, "enum") ||
                       coding_outline_word_match(p, "union") ||
                       coding_outline_word_match(p, "class")) {
                char kind[16] = {0};
                coding_outline_read_ident(p, kind, sizeof(kind));
                const char* q = coding_outline_skip_ws(p + strlen(kind));
                char        name[128] = {0};
                coding_outline_read_ident(q, name, sizeof(name));
                if (name[0] && (saw_open || strchr(raw, ';') == NULL)) {
                    int idx_s = coding_outline_vec_push(out, kind, name, line_no, line_no, 0);
                    if (idx_s >= 0 &&
                        (saw_open || (i + 1 < fl->count && strchr(fl->lines[i + 1], '{')))) {
                        pending_idx = idx_s;
                        pending_target_depth = 0;
                    }
                }
            } else {
                char fname[128] = {0};
                if (try_extract_c_func(fl, i, fname, sizeof(fname))) {
                    int idx_f = coding_outline_vec_push(out, "func", fname, line_no, line_no, 0);
                    if (idx_f >= 0) {
                        pending_idx = idx_f;
                        pending_target_depth = 0;
                    }
                }
            }
        }

        if (pending_idx >= 0 && (saw_close || depth > 0) && next_depth <= pending_target_depth) {
            out->items[pending_idx].end_line = line_no;
            pending_idx = -1;
        }
        if (in_typedef_block && saw_close && next_depth == 0) {
            if (typedef_idx >= 0) {
                out->items[typedef_idx].end_line = line_no;
                /* Extract typedef alias after closing '}' */
                const char* cb = strrchr(raw, '}');
                if (cb) {
                    const char* an = coding_outline_skip_ws(cb + 1);
                    char        alias[128] = {0};
                    coding_outline_read_ident(an, alias, sizeof(alias));
                    if (alias[0]) {
                        snprintf(out->items[typedef_idx].name,
                                 sizeof(out->items[typedef_idx].name),
                                 "%s",
                                 alias);
                    }
                }
            }
            in_typedef_block = false;
            typedef_idx = -1;
        }

        depth = next_depth;
    }
}

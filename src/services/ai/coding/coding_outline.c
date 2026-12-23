#include "services/ai/coding/coding_outline.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define OUTLINE_MAX_FILE_BYTES (16 * 1024 * 1024)
#define OUTLINE_DEFAULT_MAX_SYMBOLS 120
#define OUTLINE_HARD_MAX_SYMBOLS 400

typedef struct {
    char  kind[24];
    char  name[128];
    int   start_line;
    int   end_line;
    int   level; /* heading level for MD, indent for PY, start depth for braces */
} outline_sym_t;

typedef struct {
    outline_sym_t* items;
    size_t         count;
    size_t         cap;
    int            max_symbols;
    bool           truncated;
} outline_vec_t;

static void
ov_free(outline_vec_t* v)
{
    if (!v) {
        return;
    }
    free(v->items);
    v->items = NULL;
    v->count = 0;
    v->cap = 0;
}

static int
ov_push(outline_vec_t* v, const char* kind, const char* name, int start_line, int end_line, int level)
{
    if (!v || !kind || !name || !name[0]) {
        return -1;
    }
    if ((int)v->count >= v->max_symbols) {
        v->truncated = true;
        return -1;
    }
    if (v->count >= v->cap) {
        size_t ncap = (v->cap == 0) ? 32 : v->cap * 2;
        outline_sym_t* ni = (outline_sym_t*)realloc(v->items, ncap * sizeof(outline_sym_t));
        if (!ni) {
            v->truncated = true;
            return -1;
        }
        v->items = ni;
        v->cap = ncap;
    }
    outline_sym_t* s = &v->items[v->count];
    memset(s, 0, sizeof(*s));
    snprintf(s->kind, sizeof(s->kind), "%s", kind);
    snprintf(s->name, sizeof(s->name), "%s", name);
    s->start_line = start_line;
    s->end_line = end_line > 0 ? end_line : start_line;
    s->level = level;
    return (int)(v->count++);
}

typedef struct {
    char** lines;
    size_t count;
    size_t cap;
} file_lines_t;

static void
fl_free(file_lines_t* fl)
{
    if (!fl) {
        return;
    }
    for (size_t i = 0; i < fl->count; i++) {
        free(fl->lines[i]);
    }
    free(fl->lines);
    fl->lines = NULL;
    fl->count = 0;
    fl->cap = 0;
}

static bool
buf_looks_binary(const char* data, size_t len)
{
    size_t check = len < 8192 ? len : 8192;
    for (size_t i = 0; i < check; i++) {
        if (data[i] == '\0') {
            return true;
        }
    }
    return false;
}

static int
load_file_lines(const char* filepath, file_lines_t* fl, char* err_buf, size_t err_cap)
{
    memset(fl, 0, sizeof(*fl));
    struct stat st;
    if (stat(filepath, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "file does not exist or is not a regular file");
        }
        return -1;
    }
    if (st.st_size > OUTLINE_MAX_FILE_BYTES) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "file exceeds 16MB limit");
        }
        return -1;
    }
    FILE* fp = fopen(filepath, "rb");
    if (!fp) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to open file");
        }
        return -1;
    }
    char   peek[8192];
    size_t pn = fread(peek, 1, sizeof(peek), fp);
    if (buf_looks_binary(peek, pn)) {
        fclose(fp);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "file appears to be binary");
        }
        return -1;
    }
    if (fseeko(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to rewind file");
        }
        return -1;
    }

    char*   line = NULL;
    size_t  lcap = 0;
    ssize_t llen = 0;
    while ((llen = getline(&line, &lcap, fp)) >= 0) {
        while (llen > 0 && (line[llen - 1] == '\n' || line[llen - 1] == '\r')) {
            line[--llen] = '\0';
        }
        if (fl->count >= fl->cap) {
            size_t ncap = (fl->cap == 0) ? 256 : fl->cap * 2;
            char** nl = (char**)realloc(fl->lines, ncap * sizeof(char*));
            if (!nl) {
                free(line);
                fclose(fp);
                fl_free(fl);
                if (err_buf && err_cap > 0) {
                    snprintf(err_buf, err_cap, "out of memory");
                }
                return -1;
            }
            fl->lines = nl;
            fl->cap = ncap;
        }
        fl->lines[fl->count] = (char*)malloc((size_t)llen + 1);
        if (!fl->lines[fl->count]) {
            free(line);
            fclose(fp);
            fl_free(fl);
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "out of memory");
            }
            return -1;
        }
        memcpy(fl->lines[fl->count], line, (size_t)llen + 1);
        fl->count++;
    }
    free(line);
    fclose(fp);
    return 0;
}

static bool
is_ident_char(unsigned char c)
{
    return isalnum(c) || c == '_' || c == '$';
}

static const char*
skip_ws(const char* p)
{
    while (p && (*p == ' ' || *p == '\t')) {
        p++;
    }
    return p;
}

static int
count_indent(const char* line)
{
    int ind = 0;
    for (const char* p = line; *p; p++) {
        if (*p == ' ') {
            ind++;
        } else if (*p == '\t') {
            ind += 4;
        } else {
            return ind;
        }
    }
    return -1; /* blank */
}

static void
read_ident(const char* p, char* out, size_t cap)
{
    size_t n = 0;
    while (*p && is_ident_char((unsigned char)*p) && n + 1 < cap) {
        out[n++] = *p++;
    }
    out[n] = '\0';
}

static bool
word_match(const char* p, const char* word)
{
    size_t wl = strlen(word);
    return strncmp(p, word, wl) == 0 && !is_ident_char((unsigned char)p[wl]);
}

static const char*
get_ext(const char* path)
{
    if (!path) {
        return "";
    }
    const char* slash = strrchr(path, '/');
    const char* base = slash ? slash + 1 : path;
    const char* dot = strrchr(base, '.');
    return dot ? dot + 1 : "";
}

typedef struct {
    bool in_block_comment;
    char quote; /* 0, '"', '\'' */
} lex_state_t;

static void
update_brace_delta(const char* line, lex_state_t* st, int* out_delta, bool* out_saw_open, bool* out_saw_close, bool c_style_comments)
{
    int  delta = 0;
    bool saw_open = false;
    bool saw_close = false;
    for (const char* p = line; *p; p++) {
        if (st->in_block_comment) {
            if (*p == '*' && p[1] == '/') {
                st->in_block_comment = false;
                p++;
            }
            continue;
        }
        if (st->quote) {
            if (*p == '\\' && p[1]) {
                p++;
                continue;
            }
            if (*p == st->quote) {
                st->quote = 0;
            }
            continue;
        }
        if (c_style_comments && *p == '/' && p[1] == '/') {
            break;
        }
        if (c_style_comments && *p == '/' && p[1] == '*') {
            st->in_block_comment = true;
            p++;
            continue;
        }
        if (*p == '"' || *p == '\'') {
            st->quote = *p;
            continue;
        }
        if (*p == '{') {
            delta++;
            saw_open = true;
        } else if (*p == '}') {
            delta--;
            saw_close = true;
        }
    }
    *out_delta = delta;
    if (out_saw_open) {
        *out_saw_open = saw_open;
    }
    if (out_saw_close) {
        *out_saw_close = saw_close;
    }
}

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
c_func_body_follows(const file_lines_t* fl, size_t start_idx, size_t* out_brace_line)
{
    int parens = 0;
    bool saw_paren = false;
    size_t limit = start_idx + 12;
    if (limit > fl->count) {
        limit = fl->count;
    }
    for (size_t i = start_idx; i < limit; i++) {
        const char* p = fl->lines[i];
        bool in_str = false;
        char q = 0;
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
try_extract_c_func(const file_lines_t* fl, size_t idx, char* out_name, size_t name_cap)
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
    while (start > line && (is_ident_char((unsigned char)start[-1]) || start[-1] == ':')) {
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

static void
scan_c_like(const file_lines_t* fl, outline_vec_t* out)
{
    lex_state_t st = {0};
    int         depth = 0;
    int         pending_idx = -1;
    int         pending_target_depth = 0;
    bool        in_typedef_block = false;
    int         typedef_idx = -1;

    for (size_t i = 0; i < fl->count; i++) {
        const char* raw = fl->lines[i];
        const char* p = skip_ws(raw);
        int         line_no = (int)(i + 1);
        int         delta = 0;
        bool        saw_open = false;
        bool        saw_close = false;
        bool        was_in_comment = st.in_block_comment;

        update_brace_delta(raw, &st, &delta, &saw_open, &saw_close, true);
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
                char title[96];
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
                    ov_push(out, "section", title, line_no, line_no, 0);
                }
            } else if (word_match(p, "typedef")) {
                const char* q = skip_ws(p + 7);
                const char* kind = "typedef";
                if (word_match(q, "struct")) {
                    kind = "struct";
                    q = skip_ws(q + 6);
                } else if (word_match(q, "enum")) {
                    kind = "enum";
                    q = skip_ws(q + 4);
                } else if (word_match(q, "union")) {
                    kind = "union";
                    q = skip_ws(q + 5);
                }
                if (saw_open && next_depth > 0) {
                    char name[128] = {0};
                    if (*q && *q != '{' && is_ident_char((unsigned char)*q)) {
                        read_ident(q, name, sizeof(name));
                    } else {
                        snprintf(name, sizeof(name), "<anonymous>");
                    }
                    typedef_idx = ov_push(out, kind, name, line_no, line_no, 0);
                    in_typedef_block = (typedef_idx >= 0);
                } else if (strcmp(kind, "typedef") != 0 && *q && is_ident_char((unsigned char)*q)) {
                    char name[128] = {0};
                    read_ident(q, name, sizeof(name));
                    ov_push(out, kind, name, line_no, line_no, 0);
                }
            } else if (word_match(p, "struct") || word_match(p, "enum") ||
                       word_match(p, "union") || word_match(p, "class")) {
                char kind[16] = {0};
                read_ident(p, kind, sizeof(kind));
                const char* q = skip_ws(p + strlen(kind));
                char name[128] = {0};
                read_ident(q, name, sizeof(name));
                if (name[0] && (saw_open || strchr(raw, ';') == NULL)) {
                    int idx_s = ov_push(out, kind, name, line_no, line_no, 0);
                    if (idx_s >= 0 && (saw_open || (i + 1 < fl->count && strchr(fl->lines[i + 1], '{')))) {
                        pending_idx = idx_s;
                        pending_target_depth = 0;
                    }
                }
            } else {
                char fname[128] = {0};
                if (try_extract_c_func(fl, i, fname, sizeof(fname))) {
                    int idx_f = ov_push(out, "func", fname, line_no, line_no, 0);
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
                    const char* an = skip_ws(cb + 1);
                    char alias[128] = {0};
                    read_ident(an, alias, sizeof(alias));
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

static void
scan_js_ts_range(const file_lines_t* fl, size_t start_i, size_t end_i, outline_vec_t* out)
{
    lex_state_t st = {0};
    int         depth = 0;
    int         open_stack[64];
    int         stack_top = 0;

    for (size_t i = start_i; i < end_i && i < fl->count; i++) {
        const char* raw = fl->lines[i];
        const char* p = skip_ws(raw);
        int         line_no = (int)(i + 1);
        int         delta = 0;
        bool        saw_open = false;
        bool        saw_close = false;
        bool        was_in_comment = st.in_block_comment;

        update_brace_delta(raw, &st, &delta, &saw_open, &saw_close, true);
        int prev_depth = depth;
        depth += delta;
        if (depth < 0) {
            depth = 0;
        }

        if (!was_in_comment && prev_depth <= 1 && p && p[0]) {
            const char* q = p;
            if (word_match(q, "export")) {
                q = skip_ws(q + 6);
                if (word_match(q, "default")) {
                    q = skip_ws(q + 7);
                }
            }
            if (word_match(q, "async")) {
                q = skip_ws(q + 5);
            }
            char kind[24] = {0};
            char name[128] = {0};
            if (word_match(q, "function")) {
                snprintf(kind, sizeof(kind), "function");
                q = skip_ws(q + 8);
                if (*q == '*') {
                    q = skip_ws(q + 1);
                }
                read_ident(q, name, sizeof(name));
            } else if (word_match(q, "class") || word_match(q, "interface") ||
                       word_match(q, "type") || word_match(q, "enum")) {
                read_ident(q, kind, sizeof(kind));
                q = skip_ws(q + strlen(kind));
                read_ident(q, name, sizeof(name));
            } else if (prev_depth == 0 && (word_match(q, "const") || word_match(q, "let"))) {
                size_t kwl = word_match(q, "const") ? 5 : 3;
                const char* np = skip_ws(q + kwl);
                read_ident(np, name, sizeof(name));
                if (name[0] && (strstr(raw, "=>") != NULL || strstr(raw, "function") != NULL)) {
                    snprintf(kind, sizeof(kind), "func");
                } else {
                    name[0] = '\0';
                }
            }
            if (kind[0] && name[0]) {
                int idx_s = ov_push(out, kind, name, line_no, line_no, prev_depth);
                if (idx_s >= 0 && saw_open && depth > prev_depth && stack_top < 64) {
                    open_stack[stack_top++] = idx_s;
                }
            }
        }

        while (stack_top > 0 && depth <= out->items[open_stack[stack_top - 1]].level) {
            out->items[open_stack[--stack_top]].end_line = line_no;
        }
    }
}

static void
scan_vue_svelte(const file_lines_t* fl, outline_vec_t* out)
{
    size_t script_start = 0;
    bool   in_script = false;
    int    block_idx = -1;
    char   block_end_tag[32] = {0};

    for (size_t i = 0; i < fl->count; i++) {
        const char* p = skip_ws(fl->lines[i]);
        int         line_no = (int)(i + 1);
        if (!in_script && block_idx < 0) {
            if (strncmp(p, "<template", 9) == 0 && (p[9] == '>' || p[9] == ' ' || p[9] == '\0')) {
                block_idx = ov_push(out, "section", "template", line_no, line_no, 0);
                snprintf(block_end_tag, sizeof(block_end_tag), "</template>");
            } else if (strncmp(p, "<script", 7) == 0 && (p[7] == '>' || p[7] == ' ' || p[7] == '\0')) {
                block_idx = ov_push(out, "section", "script", line_no, line_no, 0);
                snprintf(block_end_tag, sizeof(block_end_tag), "</script>");
                in_script = true;
                script_start = i + 1;
            } else if (strncmp(p, "<style", 6) == 0 && (p[6] == '>' || p[6] == ' ' || p[6] == '\0')) {
                block_idx = ov_push(out, "section", "style", line_no, line_no, 0);
                snprintf(block_end_tag, sizeof(block_end_tag), "</style>");
            }
        } else if (block_end_tag[0] && strstr(p, block_end_tag) != NULL) {
            if (block_idx >= 0) {
                out->items[block_idx].end_line = line_no;
            }
            if (in_script) {
                scan_js_ts_range(fl, script_start, i, out);
                in_script = false;
            }
            block_idx = -1;
            block_end_tag[0] = '\0';
        }
    }
}

static void
scan_python(const file_lines_t* fl, outline_vec_t* out)
{
    int stack[64];
    int top = 0;

    for (size_t i = 0; i < fl->count; i++) {
        const char* raw = fl->lines[i];
        int         ind = count_indent(raw);
        if (ind < 0) {
            continue;
        }
        const char* p = skip_ws(raw);
        if (*p == '#') {
            continue;
        }
        int line_no = (int)(i + 1);
        while (top > 0 && ind <= out->items[stack[top - 1]].level) {
            out->items[stack[--top]].end_line = line_no - 1;
        }
        char kind[16] = {0};
        char name[128] = {0};
        if (word_match(p, "async")) {
            const char* q = skip_ws(p + 5);
            if (word_match(q, "def")) {
                snprintf(kind, sizeof(kind), "def");
                read_ident(skip_ws(q + 3), name, sizeof(name));
            }
        } else if (word_match(p, "def")) {
            snprintf(kind, sizeof(kind), "def");
            read_ident(skip_ws(p + 3), name, sizeof(name));
        } else if (word_match(p, "class")) {
            snprintf(kind, sizeof(kind), "class");
            read_ident(skip_ws(p + 5), name, sizeof(name));
        }
        if (kind[0] && name[0]) {
            int idx_s = ov_push(out, kind, name, line_no, (int)fl->count, ind);
            if (idx_s >= 0 && top < 64) {
                stack[top++] = idx_s;
            }
        }
    }
    while (top > 0) {
        out->items[stack[--top]].end_line = (int)fl->count;
    }
}

static void
scan_go(const file_lines_t* fl, outline_vec_t* out)
{
    lex_state_t st = {0};
    int         depth = 0;
    int         open_idx = -1;

    for (size_t i = 0; i < fl->count; i++) {
        const char* raw = fl->lines[i];
        const char* p = skip_ws(raw);
        int         line_no = (int)(i + 1);
        int         delta = 0;
        bool        saw_open = false;
        bool        saw_close = false;
        bool        was_in_comment = st.in_block_comment;
        update_brace_delta(raw, &st, &delta, &saw_open, &saw_close, true);
        int prev_depth = depth;
        depth += delta;
        if (depth < 0) {
            depth = 0;
        }
        if (!was_in_comment && prev_depth == 0 && p && p[0]) {
            if (word_match(p, "func")) {
                const char* q = skip_ws(p + 4);
                if (*q == '(') {
                    const char* rp = strchr(q, ')');
                    if (rp) {
                        q = skip_ws(rp + 1);
                    }
                }
                char name[128] = {0};
                read_ident(q, name, sizeof(name));
                if (name[0]) {
                    int idx_s = ov_push(out, "func", name, line_no, line_no, 0);
                    if (idx_s >= 0 && saw_open && depth > 0) {
                        open_idx = idx_s;
                    }
                }
            } else if (word_match(p, "type")) {
                const char* q = skip_ws(p + 4);
                char name[128] = {0};
                read_ident(q, name, sizeof(name));
                q = skip_ws(q + strlen(name));
                if (name[0] && (word_match(q, "struct") || word_match(q, "interface"))) {
                    char kind[16] = {0};
                    read_ident(q, kind, sizeof(kind));
                    int idx_s = ov_push(out, kind, name, line_no, line_no, 0);
                    if (idx_s >= 0 && saw_open && depth > 0) {
                        open_idx = idx_s;
                    }
                }
            }
        }
        if (open_idx >= 0 && saw_close && depth == 0) {
            out->items[open_idx].end_line = line_no;
            open_idx = -1;
        }
    }
}

static void
scan_rust(const file_lines_t* fl, outline_vec_t* out)
{
    lex_state_t st = {0};
    int         depth = 0;
    int         stack[64];
    int         top = 0;

    for (size_t i = 0; i < fl->count; i++) {
        const char* raw = fl->lines[i];
        const char* p = skip_ws(raw);
        int         line_no = (int)(i + 1);
        int         delta = 0;
        bool        saw_open = false;
        bool        saw_close = false;
        bool        was_in_comment = st.in_block_comment;
        update_brace_delta(raw, &st, &delta, &saw_open, &saw_close, true);
        int prev_depth = depth;
        depth += delta;
        if (depth < 0) {
            depth = 0;
        }
        if (!was_in_comment && prev_depth <= 1 && p && p[0]) {
            const char* q = p;
            if (word_match(q, "pub")) {
                q = skip_ws(q + 3);
                if (*q == '(') {
                    const char* rp = strchr(q, ')');
                    if (rp) {
                        q = skip_ws(rp + 1);
                    }
                }
            }
            while (word_match(q, "async") || word_match(q, "unsafe") || word_match(q, "const")) {
                char skip[16] = {0};
                read_ident(q, skip, sizeof(skip));
                q = skip_ws(q + strlen(skip));
            }
            char kind[16] = {0};
            char name[128] = {0};
            if (word_match(q, "fn") || word_match(q, "struct") || word_match(q, "enum") ||
                word_match(q, "trait") || word_match(q, "impl")) {
                read_ident(q, kind, sizeof(kind));
                q = skip_ws(q + strlen(kind));
                if (strcmp(kind, "impl") == 0) {
                    size_t n = 0;
                    while (*q && *q != '{' && n + 1 < sizeof(name)) {
                        name[n++] = *q++;
                    }
                    while (n > 0 && isspace((unsigned char)name[n - 1])) {
                        n--;
                    }
                    name[n] = '\0';
                } else {
                    read_ident(q, name, sizeof(name));
                }
            }
            if (kind[0] && name[0]) {
                int idx_s = ov_push(out, kind, name, line_no, line_no, prev_depth);
                if (idx_s >= 0 && saw_open && depth > prev_depth && top < 64) {
                    stack[top++] = idx_s;
                }
            }
        }
        while (top > 0 && depth <= out->items[stack[top - 1]].level) {
            out->items[stack[--top]].end_line = line_no;
        }
    }
}

static void
scan_markdown(const file_lines_t* fl, outline_vec_t* out)
{
    bool in_fence = false;
    int  stack[8];
    int  top = 0;

    for (size_t i = 0; i < fl->count; i++) {
        const char* p = fl->lines[i];
        if (strncmp(p, "```", 3) == 0 || strncmp(p, "~~~", 3) == 0) {
            in_fence = !in_fence;
            continue;
        }
        if (in_fence || p[0] != '#') {
            continue;
        }
        int lvl = 0;
        while (p[lvl] == '#') {
            lvl++;
        }
        if (lvl < 1 || lvl > 6 || p[lvl] != ' ') {
            continue;
        }
        const char* title = skip_ws(p + lvl);
        if (!title || !title[0]) {
            continue;
        }
        int line_no = (int)(i + 1);
        while (top > 0 && lvl <= out->items[stack[top - 1]].level) {
            out->items[stack[--top]].end_line = line_no - 1;
        }
        int idx_s = ov_push(out, "heading", title, line_no, (int)fl->count, lvl);
        if (idx_s >= 0 && top < 8) {
            stack[top++] = idx_s;
        }
    }
    while (top > 0) {
        out->items[stack[--top]].end_line = (int)fl->count;
    }
}

static void
scan_json(const file_lines_t* fl, outline_vec_t* out)
{
    lex_state_t st = {0};
    int         depth = 0;
    int         open_idx = -1;

    for (size_t i = 0; i < fl->count; i++) {
        const char* raw = fl->lines[i];
        const char* p = skip_ws(raw);
        int         line_no = (int)(i + 1);
        int         prev_depth = depth;

        if (prev_depth == 1 && *p == '"') {
            const char* q = p + 1;
            char key[128] = {0};
            size_t n = 0;
            while (*q && *q != '"' && n + 1 < sizeof(key)) {
                key[n++] = *q++;
            }
            key[n] = '\0';
            if (*q == '"' && key[0]) {
                const char* after = skip_ws(q + 1);
                if (*after == ':') {
                    open_idx = ov_push(out, "key", key, line_no, line_no, 1);
                }
            }
        }

        int  delta = 0;
        bool saw_close = false;
        for (const char* c = raw; *c; c++) {
            if (st.quote) {
                if (*c == '\\' && c[1]) {
                    c++;
                    continue;
                }
                if (*c == st.quote) {
                    st.quote = 0;
                }
                continue;
            }
            if (*c == '"') {
                st.quote = '"';
            } else if (*c == '{' || *c == '[') {
                delta++;
            } else if (*c == '}' || *c == ']') {
                delta--;
                saw_close = true;
            }
        }
        depth += delta;
        if (depth < 0) {
            depth = 0;
        }
        if (open_idx >= 0 && saw_close && depth <= 1) {
            out->items[open_idx].end_line = line_no;
            open_idx = -1;
        }
    }
}

int
coding_outline_file(const char*    filepath,
                    int            max_symbols,
                    csilk_json_t** out_symbols,
                    int*           out_total_lines,
                    bool*          out_truncated,
                    char*          err_buf,
                    size_t         err_cap)
{
    if (!filepath || !filepath[0] || !out_symbols) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "filepath is required");
        }
        return -1;
    }
    if (max_symbols <= 0) {
        max_symbols = OUTLINE_DEFAULT_MAX_SYMBOLS;
    }
    if (max_symbols > OUTLINE_HARD_MAX_SYMBOLS) {
        max_symbols = OUTLINE_HARD_MAX_SYMBOLS;
    }

    file_lines_t fl;
    if (load_file_lines(filepath, &fl, err_buf, err_cap) != 0) {
        return -1;
    }

    outline_vec_t ov;
    memset(&ov, 0, sizeof(ov));
    ov.max_symbols = max_symbols;

    const char* ext = get_ext(filepath);
    if (strcasecmp(ext, "c") == 0 || strcasecmp(ext, "h") == 0 ||
        strcasecmp(ext, "cc") == 0 || strcasecmp(ext, "cpp") == 0 ||
        strcasecmp(ext, "cxx") == 0 || strcasecmp(ext, "hpp") == 0 ||
        strcasecmp(ext, "hh") == 0) {
        scan_c_like(&fl, &ov);
    } else if (strcasecmp(ext, "js") == 0 || strcasecmp(ext, "mjs") == 0 ||
               strcasecmp(ext, "cjs") == 0 || strcasecmp(ext, "ts") == 0 ||
               strcasecmp(ext, "tsx") == 0 || strcasecmp(ext, "jsx") == 0) {
        scan_js_ts_range(&fl, 0, fl.count, &ov);
    } else if (strcasecmp(ext, "vue") == 0 || strcasecmp(ext, "svelte") == 0) {
        scan_vue_svelte(&fl, &ov);
    } else if (strcasecmp(ext, "py") == 0) {
        scan_python(&fl, &ov);
    } else if (strcasecmp(ext, "go") == 0) {
        scan_go(&fl, &ov);
    } else if (strcasecmp(ext, "rs") == 0) {
        scan_rust(&fl, &ov);
    } else if (strcasecmp(ext, "md") == 0 || strcasecmp(ext, "markdown") == 0) {
        scan_markdown(&fl, &ov);
    } else if (strcasecmp(ext, "json") == 0) {
        scan_json(&fl, &ov);
    } else {
        scan_c_like(&fl, &ov);
    }

    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < ov.count; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "kind", ov.items[i].kind);
        csilk_json_add_string(o, "name", ov.items[i].name);
        csilk_json_add_number(o, "start_line", (double)ov.items[i].start_line);
        csilk_json_add_number(o, "end_line", (double)ov.items[i].end_line);
        csilk_json_array_append(arr, o);
    }

    if (out_total_lines) {
        *out_total_lines = (int)fl.count;
    }
    if (out_truncated) {
        *out_truncated = ov.truncated;
    }
    *out_symbols = arr;

    ov_free(&ov);
    fl_free(&fl);
    return 0;
}

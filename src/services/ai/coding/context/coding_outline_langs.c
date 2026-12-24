#include "services/ai/coding/context/coding_outline_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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
scan_js_ts_range(const coding_outline_lines_t* fl, size_t start_i, size_t end_i, coding_outline_vec_t* out)
{
    coding_outline_lex_t st = {0};
    int         depth = 0;
    int         open_stack[64];
    int         stack_top = 0;

    for (size_t i = start_i; i < end_i && i < fl->count; i++) {
        const char* raw = fl->lines[i];
        const char* p = coding_outline_skip_ws(raw);
        int         line_no = (int)(i + 1);
        int         delta = 0;
        bool        saw_open = false;
        bool        saw_close = false;
        bool        was_in_comment = st.in_block_comment;

        coding_outline_update_brace_delta(raw, &st, &delta, &saw_open, &saw_close, true);
        int prev_depth = depth;
        depth += delta;
        if (depth < 0) {
            depth = 0;
        }

        if (!was_in_comment && prev_depth <= 1 && p && p[0]) {
            const char* q = p;
            if (coding_outline_word_match(q, "export")) {
                q = coding_outline_skip_ws(q + 6);
                if (coding_outline_word_match(q, "default")) {
                    q = coding_outline_skip_ws(q + 7);
                }
            }
            if (coding_outline_word_match(q, "async")) {
                q = coding_outline_skip_ws(q + 5);
            }
            char kind[24] = {0};
            char name[128] = {0};
            if (coding_outline_word_match(q, "function")) {
                snprintf(kind, sizeof(kind), "function");
                q = coding_outline_skip_ws(q + 8);
                if (*q == '*') {
                    q = coding_outline_skip_ws(q + 1);
                }
                coding_outline_read_ident(q, name, sizeof(name));
            } else if (coding_outline_word_match(q, "class") || coding_outline_word_match(q, "interface") ||
                       coding_outline_word_match(q, "type") || coding_outline_word_match(q, "enum")) {
                coding_outline_read_ident(q, kind, sizeof(kind));
                q = coding_outline_skip_ws(q + strlen(kind));
                coding_outline_read_ident(q, name, sizeof(name));
            } else if (prev_depth == 0 && (coding_outline_word_match(q, "const") || coding_outline_word_match(q, "let"))) {
                size_t kwl = coding_outline_word_match(q, "const") ? 5 : 3;
                const char* np = coding_outline_skip_ws(q + kwl);
                coding_outline_read_ident(np, name, sizeof(name));
                if (name[0] && (strstr(raw, "=>") != NULL || strstr(raw, "function") != NULL)) {
                    snprintf(kind, sizeof(kind), "func");
                } else {
                    name[0] = '\0';
                }
            }
            if (kind[0] && name[0]) {
                int idx_s = coding_outline_vec_push(out, kind, name, line_no, line_no, prev_depth);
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
scan_vue_svelte(const coding_outline_lines_t* fl, coding_outline_vec_t* out)
{
    size_t script_start = 0;
    bool   in_script = false;
    int    block_idx = -1;
    char   block_end_tag[32] = {0};

    for (size_t i = 0; i < fl->count; i++) {
        const char* p = coding_outline_skip_ws(fl->lines[i]);
        int         line_no = (int)(i + 1);
        if (!in_script && block_idx < 0) {
            if (strncmp(p, "<template", 9) == 0 && (p[9] == '>' || p[9] == ' ' || p[9] == '\0')) {
                block_idx = coding_outline_vec_push(out, "section", "template", line_no, line_no, 0);
                snprintf(block_end_tag, sizeof(block_end_tag), "</template>");
            } else if (strncmp(p, "<script", 7) == 0 && (p[7] == '>' || p[7] == ' ' || p[7] == '\0')) {
                block_idx = coding_outline_vec_push(out, "section", "script", line_no, line_no, 0);
                snprintf(block_end_tag, sizeof(block_end_tag), "</script>");
                in_script = true;
                script_start = i + 1;
            } else if (strncmp(p, "<style", 6) == 0 && (p[6] == '>' || p[6] == ' ' || p[6] == '\0')) {
                block_idx = coding_outline_vec_push(out, "section", "style", line_no, line_no, 0);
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
scan_python(const coding_outline_lines_t* fl, coding_outline_vec_t* out)
{
    int stack[64];
    int top = 0;

    for (size_t i = 0; i < fl->count; i++) {
        const char* raw = fl->lines[i];
        int         ind = count_indent(raw);
        if (ind < 0) {
            continue;
        }
        const char* p = coding_outline_skip_ws(raw);
        if (*p == '#') {
            continue;
        }
        int line_no = (int)(i + 1);
        while (top > 0 && ind <= out->items[stack[top - 1]].level) {
            out->items[stack[--top]].end_line = line_no - 1;
        }
        char kind[16] = {0};
        char name[128] = {0};
        if (coding_outline_word_match(p, "async")) {
            const char* q = coding_outline_skip_ws(p + 5);
            if (coding_outline_word_match(q, "def")) {
                snprintf(kind, sizeof(kind), "def");
                coding_outline_read_ident(coding_outline_skip_ws(q + 3), name, sizeof(name));
            }
        } else if (coding_outline_word_match(p, "def")) {
            snprintf(kind, sizeof(kind), "def");
            coding_outline_read_ident(coding_outline_skip_ws(p + 3), name, sizeof(name));
        } else if (coding_outline_word_match(p, "class")) {
            snprintf(kind, sizeof(kind), "class");
            coding_outline_read_ident(coding_outline_skip_ws(p + 5), name, sizeof(name));
        }
        if (kind[0] && name[0]) {
            int idx_s = coding_outline_vec_push(out, kind, name, line_no, (int)fl->count, ind);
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
scan_go(const coding_outline_lines_t* fl, coding_outline_vec_t* out)
{
    coding_outline_lex_t st = {0};
    int         depth = 0;
    int         open_idx = -1;

    for (size_t i = 0; i < fl->count; i++) {
        const char* raw = fl->lines[i];
        const char* p = coding_outline_skip_ws(raw);
        int         line_no = (int)(i + 1);
        int         delta = 0;
        bool        saw_open = false;
        bool        saw_close = false;
        bool        was_in_comment = st.in_block_comment;
        coding_outline_update_brace_delta(raw, &st, &delta, &saw_open, &saw_close, true);
        int prev_depth = depth;
        depth += delta;
        if (depth < 0) {
            depth = 0;
        }
        if (!was_in_comment && prev_depth == 0 && p && p[0]) {
            if (coding_outline_word_match(p, "func")) {
                const char* q = coding_outline_skip_ws(p + 4);
                if (*q == '(') {
                    const char* rp = strchr(q, ')');
                    if (rp) {
                        q = coding_outline_skip_ws(rp + 1);
                    }
                }
                char name[128] = {0};
                coding_outline_read_ident(q, name, sizeof(name));
                if (name[0]) {
                    int idx_s = coding_outline_vec_push(out, "func", name, line_no, line_no, 0);
                    if (idx_s >= 0 && saw_open && depth > 0) {
                        open_idx = idx_s;
                    }
                }
            } else if (coding_outline_word_match(p, "type")) {
                const char* q = coding_outline_skip_ws(p + 4);
                char name[128] = {0};
                coding_outline_read_ident(q, name, sizeof(name));
                q = coding_outline_skip_ws(q + strlen(name));
                if (name[0] && (coding_outline_word_match(q, "struct") || coding_outline_word_match(q, "interface"))) {
                    char kind[16] = {0};
                    coding_outline_read_ident(q, kind, sizeof(kind));
                    int idx_s = coding_outline_vec_push(out, kind, name, line_no, line_no, 0);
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
scan_rust(const coding_outline_lines_t* fl, coding_outline_vec_t* out)
{
    coding_outline_lex_t st = {0};
    int         depth = 0;
    int         stack[64];
    int         top = 0;

    for (size_t i = 0; i < fl->count; i++) {
        const char* raw = fl->lines[i];
        const char* p = coding_outline_skip_ws(raw);
        int         line_no = (int)(i + 1);
        int         delta = 0;
        bool        saw_open = false;
        bool        saw_close = false;
        bool        was_in_comment = st.in_block_comment;
        coding_outline_update_brace_delta(raw, &st, &delta, &saw_open, &saw_close, true);
        int prev_depth = depth;
        depth += delta;
        if (depth < 0) {
            depth = 0;
        }
        if (!was_in_comment && prev_depth <= 1 && p && p[0]) {
            const char* q = p;
            if (coding_outline_word_match(q, "pub")) {
                q = coding_outline_skip_ws(q + 3);
                if (*q == '(') {
                    const char* rp = strchr(q, ')');
                    if (rp) {
                        q = coding_outline_skip_ws(rp + 1);
                    }
                }
            }
            while (coding_outline_word_match(q, "async") || coding_outline_word_match(q, "unsafe") || coding_outline_word_match(q, "const")) {
                char skip[16] = {0};
                coding_outline_read_ident(q, skip, sizeof(skip));
                q = coding_outline_skip_ws(q + strlen(skip));
            }
            char kind[16] = {0};
            char name[128] = {0};
            if (coding_outline_word_match(q, "fn") || coding_outline_word_match(q, "struct") || coding_outline_word_match(q, "enum") ||
                coding_outline_word_match(q, "trait") || coding_outline_word_match(q, "impl")) {
                coding_outline_read_ident(q, kind, sizeof(kind));
                q = coding_outline_skip_ws(q + strlen(kind));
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
                    coding_outline_read_ident(q, name, sizeof(name));
                }
            }
            if (kind[0] && name[0]) {
                int idx_s = coding_outline_vec_push(out, kind, name, line_no, line_no, prev_depth);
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
scan_markdown(const coding_outline_lines_t* fl, coding_outline_vec_t* out)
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
        const char* title = coding_outline_skip_ws(p + lvl);
        if (!title || !title[0]) {
            continue;
        }
        int line_no = (int)(i + 1);
        while (top > 0 && lvl <= out->items[stack[top - 1]].level) {
            out->items[stack[--top]].end_line = line_no - 1;
        }
        int idx_s = coding_outline_vec_push(out, "heading", title, line_no, (int)fl->count, lvl);
        if (idx_s >= 0 && top < 8) {
            stack[top++] = idx_s;
        }
    }
    while (top > 0) {
        out->items[stack[--top]].end_line = (int)fl->count;
    }
}

static void
scan_json(const coding_outline_lines_t* fl, coding_outline_vec_t* out)
{
    coding_outline_lex_t st = {0};
    int         depth = 0;
    int         open_idx = -1;

    for (size_t i = 0; i < fl->count; i++) {
        const char* raw = fl->lines[i];
        const char* p = coding_outline_skip_ws(raw);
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
                const char* after = coding_outline_skip_ws(q + 1);
                if (*after == ':') {
                    open_idx = coding_outline_vec_push(out, "key", key, line_no, line_no, 1);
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

bool
coding_outline_scan_non_c_ext(const char*                   ext,
                              const coding_outline_lines_t* fl,
                              coding_outline_vec_t*         out)
{
    if (!ext || !fl || !out) {
        return false;
    }
    if (strcasecmp(ext, "js") == 0 || strcasecmp(ext, "mjs") == 0 ||
        strcasecmp(ext, "cjs") == 0 || strcasecmp(ext, "ts") == 0 ||
        strcasecmp(ext, "tsx") == 0 || strcasecmp(ext, "jsx") == 0) {
        scan_js_ts_range(fl, 0, fl->count, out);
        return true;
    }
    if (strcasecmp(ext, "vue") == 0 || strcasecmp(ext, "svelte") == 0) {
        scan_vue_svelte(fl, out);
        return true;
    }
    if (strcasecmp(ext, "py") == 0) {
        scan_python(fl, out);
        return true;
    }
    if (strcasecmp(ext, "go") == 0) {
        scan_go(fl, out);
        return true;
    }
    if (strcasecmp(ext, "rs") == 0) {
        scan_rust(fl, out);
        return true;
    }
    if (strcasecmp(ext, "md") == 0 || strcasecmp(ext, "markdown") == 0) {
        scan_markdown(fl, out);
        return true;
    }
    if (strcasecmp(ext, "json") == 0) {
        scan_json(fl, out);
        return true;
    }
    return false;
}

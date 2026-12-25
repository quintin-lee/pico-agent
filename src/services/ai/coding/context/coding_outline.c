#include "services/ai/coding/context/coding_outline_c_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define OUTLINE_MAX_FILE_BYTES      (16 * 1024 * 1024)
#define OUTLINE_DEFAULT_MAX_SYMBOLS 120
#define OUTLINE_HARD_MAX_SYMBOLS    400

static void
ov_free(coding_outline_vec_t* v)
{
    if (!v) {
        return;
    }
    free(v->items);
    v->items = NULL;
    v->count = 0;
    v->cap = 0;
}

int
coding_outline_vec_push(coding_outline_vec_t* v,
                        const char*           kind,
                        const char*           name,
                        int                   start_line,
                        int                   end_line,
                        int                   level)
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
        coding_outline_sym_t* ni =
            (coding_outline_sym_t*)realloc(v->items, ncap * sizeof(coding_outline_sym_t));
        if (!ni) {
            v->truncated = true;
            return -1;
        }
        v->items = ni;
        v->cap = ncap;
    }
    coding_outline_sym_t* s = &v->items[v->count];
    memset(s, 0, sizeof(*s));
    snprintf(s->kind, sizeof(s->kind), "%s", kind);
    snprintf(s->name, sizeof(s->name), "%s", name);
    s->start_line = start_line;
    s->end_line = end_line > 0 ? end_line : start_line;
    s->level = level;
    return (int)(v->count++);
}

static void
fl_free(coding_outline_lines_t* fl)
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
load_file_lines(const char* filepath, coding_outline_lines_t* fl, char* err_buf, size_t err_cap)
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

void
coding_outline_update_brace_delta(const char*           line,
                                  coding_outline_lex_t* st,
                                  int*                  out_delta,
                                  bool*                 out_saw_open,
                                  bool*                 out_saw_close,
                                  bool                  c_style_comments)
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

    coding_outline_lines_t fl;
    if (load_file_lines(filepath, &fl, err_buf, err_cap) != 0) {
        return -1;
    }

    coding_outline_vec_t ov;
    memset(&ov, 0, sizeof(ov));
    ov.max_symbols = max_symbols;

    const char* ext = get_ext(filepath);
    if (!coding_outline_scan_non_c_ext(ext, &fl, &ov)) {
        coding_outline_priv_scan_c_like(&fl, &ov);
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

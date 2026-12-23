/* coding_tools_diff.c — diff/patch engine extracted from coding_tools.c.
 *
 * Contains:
 *   - tbuf_t / tb_append / tb_append_n / tb_free   (dynamic string buffer)
 *   - line_vec_t / split_lines / lv_* / join_lines (line vectors)
 *   - buffer_looks_binary, strip_trailing_cr
 *   - simple unified-diff preview (coding_diff_generate_simple)
 *   - fuzzy line matching + hunk location
 *     (normalize_line_fuzzy, lines_equal_level, match_lines_at,
 *      find_anchor_line, find_hunk_position, coding_diff_apply_unified_internal)
 *   - coding_diff_replace_substring_internal
 *   - make_relative_display
 *   - File I/O helpers (should_skip_dir, read_entire_file,
 *     ensure_parent_dirs, write_file_atomic)
 *   - Codex multi-file patch types + executor (codex_file_op_t,
 *     coding_apply_codex_patch)
 *   - coding_run_apply_patch_verify
 *   - coding_rc_now_ms (monotonic-clock milliseconds)
 *
 * Public entry points are declared in coding_tools_diff.h;
 * coding_tools.c is the only translation unit that includes that header.
 */
#include "services/ai/coding/coding_tools_diff.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/tools/tool_helpers.h"

#define DIFF_PREVIEW_MAX_BYTES 12288

void
tb_append_n(tbuf_t* b, const char* s, size_t n)
{
    if (!b || !s || n == 0) {
        return;
    }
    if (b->len + n + 1 > b->cap) {
        size_t ncap = b->cap == 0 ? 1024 : b->cap * 2;
        while (ncap < b->len + n + 1) {
            ncap *= 2;
        }
        char* nb = (char*)realloc(b->data, ncap);
        if (!nb) {
            return;
        }
        b->data = nb;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void
tb_append(tbuf_t* b, const char* s)
{
    if (s) {
        tb_append_n(b, s, strlen(s));
    }
}

void
tb_free(tbuf_t* b)
{
    if (b) {
        free(b->data);
        b->data = NULL;
        b->len = 0;
        b->cap = 0;
    }
}

bool
should_skip_dir(const char* name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strcmp(name, ".git") == 0 ||
           strcmp(name, "node_modules") == 0 || strcmp(name, "build") == 0 ||
           strcmp(name, "target") == 0;
}

char*
read_entire_file(const char* path, size_t max_bytes, size_t* out_len)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0) {
        fclose(fp);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    if (max_bytes > 0 && sz > max_bytes) {
        fclose(fp);
        return NULL;
    }
    char* buf = (char*)malloc(sz + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = (sz > 0) ? fread(buf, 1, sz, fp) : 0;
    fclose(fp);
    buf[n] = '\0';
    if (out_len) {
        *out_len = n;
    }
    return buf;
}

int
ensure_parent_dirs(const char* file_path)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", file_path) >= (int)sizeof(tmp)) {
        return -1;
    }
    char* last_slash = strrchr(tmp, '/');
    if (!last_slash || last_slash == tmp) {
        return 0;
    }
    *last_slash = '\0';
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

int
write_file_atomic(const char* path, const char* content, size_t len)
{
    char tmp_path[PATH_MAX];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.pico-tmp-XXXXXX", path) >= (int)sizeof(tmp_path)) {
        return -1;
    }
    int fd = mkstemp(tmp_path);
    if (fd < 0) {
        return -1;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, content + off, len - off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            unlink(tmp_path);
            return -1;
        }
        off += (size_t)w;
    }
    struct stat st;
    if (stat(path, &st) == 0) {
        (void)fchmod(fd, st.st_mode & 0777);
    }
    if (close(fd) != 0) {
        unlink(tmp_path);
        return -1;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}

typedef struct {
    char** lines;
    size_t count;
} line_vec_t;

static void
lv_free(line_vec_t* lv)
{
    if (!lv) {
        return;
    }
    for (size_t i = 0; i < lv->count; i++) {
        free(lv->lines[i]);
    }
    free(lv->lines);
    lv->lines = NULL;
    lv->count = 0;
}

static bool
lv_push(line_vec_t* lv, const char* s, size_t len)
{
    char** nl = (char**)realloc(lv->lines, sizeof(char*) * (lv->count + 1));
    if (!nl) {
        return false;
    }
    lv->lines = nl;
    char* copy = (char*)malloc(len + 1);
    if (!copy) {
        return false;
    }
    if (len > 0) {
        memcpy(copy, s, len);
    }
    copy[len] = '\0';
    lv->lines[lv->count++] = copy;
    return true;
}

static line_vec_t
split_lines(const char* text, bool* had_trailing_nl)
{
    line_vec_t lv = {0};
    if (had_trailing_nl) {
        *had_trailing_nl = false;
    }
    if (!text || !text[0]) {
        return lv;
    }
    size_t tlen = strlen(text);
    if (had_trailing_nl && text[tlen - 1] == '\n') {
        *had_trailing_nl = true;
    }
    const char* p = text;
    while (*p) {
        const char* nl = strchr(p, '\n');
        if (nl) {
            lv_push(&lv, p, (size_t)(nl - p));
            p = nl + 1;
        } else {
            lv_push(&lv, p, strlen(p));
            break;
        }
    }
    return lv;
}

bool
buffer_looks_binary(const char* buf, size_t len)
{
    if (!buf || len == 0) {
        return false;
    }
    size_t scan = len > 8192 ? 8192 : len;
    return memchr(buf, '\0', scan) != NULL;
}

static void
strip_trailing_cr(line_vec_t* lv)
{
    if (!lv) {
        return;
    }
    for (size_t i = 0; i < lv->count; i++) {
        char*  s = lv->lines[i];
        size_t len = strlen(s);
        if (len > 0 && s[len - 1] == '\r') {
            s[len - 1] = '\0';
        }
    }
}

static char*
join_lines_ex(const line_vec_t* lv, bool trailing_nl, bool use_crlf, size_t* out_len)
{
    tbuf_t b = {0};
    for (size_t i = 0; i < lv->count; i++) {
        tb_append(&b, lv->lines[i]);
        if (i + 1 < lv->count || trailing_nl) {
            if (use_crlf) {
                tb_append_n(&b, "\r\n", 2);
            } else {
                tb_append_n(&b, "\n", 1);
            }
        }
    }
    if (out_len) {
        *out_len = b.len;
    }
    return b.data ? b.data : strdup("");
}

static char*
join_lines(const line_vec_t* lv, bool trailing_nl, size_t* out_len)
{
    return join_lines_ex(lv, trailing_nl, false, out_len);
}

char*
coding_diff_generate_simple(const char* path,
                     const char* old_text,
                     const char* new_text,
                     int*        out_added,
                     int*        out_removed)
{
    line_vec_t ol = split_lines(old_text, NULL);
    line_vec_t nl = split_lines(new_text, NULL);
    tbuf_t     diff = {0};
    char       hdr[PATH_MAX * 2 + 64];
    snprintf(hdr, sizeof(hdr), "--- a/%s\n+++ b/%s\n", path, path);
    tb_append(&diff, hdr);

    size_t prefix = 0;
    while (prefix < ol.count && prefix < nl.count &&
           strcmp(ol.lines[prefix], nl.lines[prefix]) == 0) {
        prefix++;
    }
    size_t suffix = 0;
    while (suffix < ol.count - prefix && suffix < nl.count - prefix &&
           strcmp(ol.lines[ol.count - 1 - suffix], nl.lines[nl.count - 1 - suffix]) == 0) {
        suffix++;
    }

    size_t old_end = ol.count - suffix;
    size_t new_end = nl.count - suffix;
    int    removed = (int)(old_end - prefix);
    int    added = (int)(new_end - prefix);
    if (out_added) {
        *out_added = added;
    }
    if (out_removed) {
        *out_removed = removed;
    }

    if (removed == 0 && added == 0) {
        lv_free(&ol);
        lv_free(&nl);
        free(diff.data);
        return strdup("");
    }

    size_t ctx_start = (prefix > 2) ? (prefix - 2) : 0;
    size_t ctx_after = (suffix > 2) ? 2 : suffix;
    char   hunk[128];
    snprintf(hunk,
             sizeof(hunk),
             "@@ -%zu,%zu +%zu,%zu @@\n",
             ctx_start + 1,
             (old_end + ctx_after) - ctx_start,
             ctx_start + 1,
             (new_end + ctx_after) - ctx_start);
    tb_append(&diff, hunk);

    for (size_t i = ctx_start; i < prefix && diff.len < DIFF_PREVIEW_MAX_BYTES; i++) {
        tb_append_n(&diff, " ", 1);
        tb_append(&diff, ol.lines[i]);
        tb_append_n(&diff, "\n", 1);
    }
    for (size_t i = prefix; i < old_end && diff.len < DIFF_PREVIEW_MAX_BYTES; i++) {
        tb_append_n(&diff, "-", 1);
        tb_append(&diff, ol.lines[i]);
        tb_append_n(&diff, "\n", 1);
    }
    for (size_t i = prefix; i < new_end && diff.len < DIFF_PREVIEW_MAX_BYTES; i++) {
        tb_append_n(&diff, "+", 1);
        tb_append(&diff, nl.lines[i]);
        tb_append_n(&diff, "\n", 1);
    }
    for (size_t i = 0; i < ctx_after && diff.len < DIFF_PREVIEW_MAX_BYTES; i++) {
        tb_append_n(&diff, " ", 1);
        tb_append(&diff, ol.lines[old_end + i]);
        tb_append_n(&diff, "\n", 1);
    }

    lv_free(&ol);
    lv_free(&nl);
    return diff.data ? diff.data : strdup("");
}

static void
normalize_line_fuzzy(const char* src, char* out, size_t cap, int level)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!src) {
        return;
    }
    size_t len = strlen(src);
    size_t start = 0;
    size_t end = len;
    if (level >= 2) {
        while (start < end && (src[start] == ' ' || src[start] == '\t')) {
            start++;
        }
    }
    if (level >= 1) {
        while (end > start && (src[end - 1] == ' ' || src[end - 1] == '\t' || src[end - 1] == '\r')) {
            end--;
        }
    }
    size_t pos = 0;
    size_t i = start;
    while (i < end && pos + 1 < cap) {
        unsigned char c = (unsigned char)src[i];
        if (level >= 3 && c == 0xe2 && i + 2 < end) {
            unsigned char c1 = (unsigned char)src[i + 1];
            unsigned char c2 = (unsigned char)src[i + 2];
            if (c1 == 0x80 && (c2 == 0x98 || c2 == 0x99)) {
                out[pos++] = '\'';
                i += 3;
                continue;
            }
            if (c1 == 0x80 && (c2 == 0x9c || c2 == 0x9d)) {
                out[pos++] = '"';
                i += 3;
                continue;
            }
            if (c1 == 0x80 && (c2 == 0x93 || c2 == 0x94)) {
                out[pos++] = '-';
                i += 3;
                continue;
            }
        } else if (level >= 3 && c == 0xc2 && i + 1 < end && (unsigned char)src[i + 1] == 0xa0) {
            out[pos++] = ' ';
            i += 2;
            continue;
        }
        out[pos++] = (char)c;
        i++;
    }
    out[pos] = '\0';
}

static bool
lines_equal_level(const char* a, const char* b, int level)
{
    if (level == 0) {
        return strcmp(a, b) == 0;
    }
    char na[2048];
    char nb[2048];
    normalize_line_fuzzy(a, na, sizeof(na), level);
    normalize_line_fuzzy(b, nb, sizeof(nb), level);
    return strcmp(na, nb) == 0;
}

static bool
match_lines_at(const line_vec_t* orig, size_t at, const line_vec_t* expected, int level)
{
    if (at + expected->count > orig->count) {
        return false;
    }
    for (size_t i = 0; i < expected->count; i++) {
        if (!lines_equal_level(orig->lines[at + i], expected->lines[i], level)) {
            return false;
        }
    }
    return true;
}

static bool
find_anchor_line(const line_vec_t* orig, size_t min_idx, const char* anchor, size_t* out_idx)
{
    if (!orig || !anchor || !anchor[0] || min_idx >= orig->count) {
        return false;
    }
    for (size_t i = min_idx; i < orig->count; i++) {
        if (strstr(orig->lines[i], anchor) != NULL) {
            *out_idx = i;
            return true;
        }
    }
    char norm_a[512];
    normalize_line_fuzzy(anchor, norm_a, sizeof(norm_a), 2);
    if (norm_a[0]) {
        for (size_t i = min_idx; i < orig->count; i++) {
            char norm_l[2048];
            normalize_line_fuzzy(orig->lines[i], norm_l, sizeof(norm_l), 2);
            if (strstr(norm_l, norm_a) != NULL) {
                *out_idx = i;
                return true;
            }
        }
    }
    return false;
}

static bool
find_hunk_position(const line_vec_t* orig,
                   size_t            min_idx,
                   size_t            hint_idx,
                   bool              has_hint,
                   const line_vec_t* expected,
                   size_t*           out_pos)
{
    if (expected->count == 0) {
        size_t pos = has_hint ? hint_idx : min_idx;
        if (pos < min_idx) {
            pos = min_idx;
        }
        if (pos > orig->count) {
            pos = orig->count;
        }
        *out_pos = pos;
        return true;
    }
    if (min_idx + expected->count > orig->count) {
        return false;
    }
    size_t max_pos = orig->count - expected->count;
    for (int level = 0; level <= 3; level++) {
        if (has_hint) {
            size_t center = hint_idx;
            if (center < min_idx) {
                center = min_idx;
            }
            if (center > max_pos) {
                center = max_pos;
            }
            if (match_lines_at(orig, center, expected, level)) {
                *out_pos = center;
                return true;
            }
            for (size_t delta = 1; delta <= 50; delta++) {
                if (center >= min_idx + delta && match_lines_at(orig, center - delta, expected, level)) {
                    *out_pos = center - delta;
                    return true;
                }
                if (center + delta <= max_pos && match_lines_at(orig, center + delta, expected, level)) {
                    *out_pos = center + delta;
                    return true;
                }
            }
        }
        for (size_t pos = min_idx; pos <= max_pos; pos++) {
            if (match_lines_at(orig, pos, expected, level)) {
                *out_pos = pos;
                return true;
            }
        }
    }
    return false;
}

int
coding_diff_apply_unified_internal(const char* old_text,
                         const char* patch,
                         char**      out_new_text,
                         size_t*     out_new_len,
                         char*       err_buf,
                         size_t      err_cap)
{
    bool       had_crlf = (old_text && strstr(old_text, "\r\n") != NULL);
    bool       trailing_nl = false;
    line_vec_t orig = split_lines(old_text, &trailing_nl);
    line_vec_t out = {0};
    line_vec_t pl = split_lines(patch, NULL);
    strip_trailing_cr(&orig);
    strip_trailing_cr(&pl);

    size_t orig_idx = 0;
    size_t pi = 0;
    int    hunk_count = 0;

    while (pi < pl.count) {
        const char* line = pl.lines[pi];
        if (strncmp(line, "@@", 2) != 0) {
            pi++;
            continue;
        }
        int    old_start = 0;
        int    old_count = 1;
        int    new_start = 0;
        int    new_count = 1;
        bool   has_hint = false;
        size_t anchor_idx = 0;
        bool   has_anchor = false;
        if (sscanf(line, "@@ -%d,%d +%d,%d @@", &old_start, &old_count, &new_start, &new_count) >= 1) {
            has_hint = (old_start > 0);
        } else if (sscanf(line, "@@ -%d +%d @@", &old_start, &new_start) >= 1) {
            has_hint = (old_start > 0);
        } else if (strcmp(line, "@@") == 0) {
            has_hint = false;
        } else if (strncmp(line, "@@ ", 3) == 0) {
            /* Codex V4A context anchor header: "@@ <symbol or line>" */
            const char* a = line + 3;
            while (*a == ' ' || *a == '\t') {
                a++;
            }
            size_t alen = strlen(a);
            if (alen >= 3 && strcmp(a + alen - 3, " @@") == 0) {
                alen -= 3;
            }
            while (alen > 0 && (a[alen - 1] == ' ' || a[alen - 1] == '\t')) {
                alen--;
            }
            if (alen > 0) {
                char anchor[512];
                size_t copy = alen < sizeof(anchor) - 1 ? alen : sizeof(anchor) - 1;
                memcpy(anchor, a, copy);
                anchor[copy] = '\0';
                if (find_anchor_line(&orig, orig_idx, anchor, &anchor_idx)) {
                    has_anchor = true;
                    has_hint = true;
                }
            }
        } else {
            snprintf(err_buf, err_cap, "invalid hunk header: %.100s", line);
            lv_free(&orig);
            lv_free(&out);
            lv_free(&pl);
            return -1;
        }

        hunk_count++;
        pi++;
        size_t     hunk_start_pi = pi;
        line_vec_t expected = {0};
        while (pi < pl.count) {
            const char* hl = pl.lines[pi];
            if (strncmp(hl, "@@", 2) == 0 || strncmp(hl, "diff --git ", 11) == 0 ||
                strncmp(hl, "*** ", 4) == 0) {
                if (strcmp(hl, "*** End of File") == 0) {
                    pi++;
                    continue;
                }
                break;
            }
            if (hl[0] == '\\') {
                pi++;
                continue;
            }
            if (hl[0] == ' ' || hl[0] == '-') {
                lv_push(&expected, hl + 1, strlen(hl + 1));
            } else if (hl[0] == '+') {
                /* insertion only */
            } else if (hl[0] == '\0' && pi + 1 == pl.count) {
                break;
            } else {
                break;
            }
            pi++;
        }
        size_t hunk_end_pi = pi;

        size_t hint_idx = has_anchor ? anchor_idx : (has_hint ? (size_t)(old_start - 1) : orig_idx);
        size_t target_idx = orig_idx;
        if (!find_hunk_position(&orig, orig_idx, hint_idx, has_hint, &expected, &target_idx)) {
            if (has_hint && !has_anchor) {
                snprintf(err_buf, err_cap, "patch context mismatch near line %d", old_start);
            } else {
                snprintf(err_buf, err_cap, "patch context mismatch for hunk %d", hunk_count);
            }
            lv_free(&expected);
            lv_free(&orig);
            lv_free(&out);
            lv_free(&pl);
            return -1;
        }
        lv_free(&expected);

        while (orig_idx < target_idx) {
            lv_push(&out, orig.lines[orig_idx], strlen(orig.lines[orig_idx]));
            orig_idx++;
        }

        for (size_t hi = hunk_start_pi; hi < hunk_end_pi; hi++) {
            const char* hl = pl.lines[hi];
            if (hl[0] == '\\') {
                continue;
            }
            if (hl[0] == ' ') {
                if (orig_idx < orig.count) {
                    lv_push(&out, orig.lines[orig_idx], strlen(orig.lines[orig_idx]));
                } else {
                    lv_push(&out, hl + 1, strlen(hl + 1));
                }
                orig_idx++;
            } else if (hl[0] == '-') {
                orig_idx++;
            } else if (hl[0] == '+') {
                lv_push(&out, hl + 1, strlen(hl + 1));
            }
        }
    }

    if (hunk_count == 0) {
        snprintf(err_buf, err_cap, "patch contains no @@ unified diff hunks");
        lv_free(&orig);
        lv_free(&out);
        lv_free(&pl);
        return -1;
    }

    while (orig_idx < orig.count) {
        lv_push(&out, orig.lines[orig_idx], strlen(orig.lines[orig_idx]));
        orig_idx++;
    }

    bool keep_nl = trailing_nl || (out.count > 0 && strchr(patch, '\n') != NULL);
    *out_new_text = join_lines_ex(&out, keep_nl, had_crlf, out_new_len);
    lv_free(&orig);
    lv_free(&out);
    lv_free(&pl);
    return 0;
}

char*
coding_diff_replace_substring_internal(const char* src,
                  const char* old_text,
                  const char* new_text,
                  bool        replace_all,
                  char*       err_buf,
                  size_t      err_cap)
{
    size_t old_len = strlen(old_text);
    size_t new_len = strlen(new_text);
    if (old_len == 0) {
        snprintf(err_buf, err_cap, "old_text must not be empty");
        return NULL;
    }
    const char* first = strstr(src, old_text);
    if (!first) {
        snprintf(err_buf, err_cap, "old_text not found in file");
        return NULL;
    }
    if (!replace_all && strstr(first + old_len, old_text) != NULL) {
        snprintf(err_buf, err_cap, "old_text matches multiple locations; provide more context or set replace_all=true");
        return NULL;
    }
    tbuf_t      out = {0};
    const char* p = src;
    while (p) {
        const char* hit = strstr(p, old_text);
        if (!hit) {
            tb_append(&out, p);
            break;
        }
        tb_append_n(&out, p, (size_t)(hit - p));
        tb_append_n(&out, new_text, new_len);
        p = hit + old_len;
        if (!replace_all) {
            tb_append(&out, p);
            break;
        }
    }
    return out.data ? out.data : strdup("");
}

const char*
make_relative_display(const char* workspace_root, const char* resolved)
{
    char root_real[PATH_MAX];
    if (workspace_root && realpath(workspace_root, root_real)) {
        size_t rlen = strlen(root_real);
        if (strncmp(resolved, root_real, rlen) == 0) {
            if (resolved[rlen] == '/') {
                return resolved + rlen + 1;
            }
            if (resolved[rlen] == '\0') {
                return ".";
            }
        }
    }
    return resolved;
}

typedef enum {
    CODEX_OP_ADD = 1,
    CODEX_OP_DELETE = 2,
    CODEX_OP_UPDATE = 3,
} codex_op_kind_t;

typedef struct {
    codex_op_kind_t kind;
    char*           path;
    char*           move_to;
    char            resolved[PATH_MAX];
    char            move_resolved[PATH_MAX];
    bool            has_move;
    line_vec_t      body;
    char*           orig_content;
    char*           new_content;
    size_t          new_len;
    char*           diff;
    int             added;
    int             removed;
    bool            failed;
    char            error[512];
} codex_file_op_t;

void
coding_run_apply_patch_verify(const ai_tool_context_t* ctx,
                       const char*              verify_cmd,
                       int                      timeout_ms,
                       csilk_json_t*            res)
{
    if (!ctx || !verify_cmd || !verify_cmd[0] || !res) {
        return;
    }
    if (timeout_ms <= 0) {
        timeout_ms = 60000;
    }
    if (timeout_ms > 180000) {
        timeout_ms = 180000;
    }
    bool allow_net = coding_sandbox_get_default_network_access();
    int64_t t0 = coding_rc_now_ms();
    coding_shell_result_t sres;
    coding_shell_run_ex(ctx->workspace_root,
                        (const char* const*)ctx->extra_writable_dirs,
                        ctx->extra_writable_dir_count,
                        NULL,
                        verify_cmd,
                        ctx->sandbox_mode,
                        allow_net,
                        timeout_ms,
                        ctx->cancel_token,
                        NULL,
                        NULL,
                        &sres);
    int64_t dt = coding_rc_now_ms() - t0;
    bool ok = (!sres.timed_out && !sres.cancelled && sres.exit_code == 0);
    csilk_json_t* vo = csilk_json_object();
    csilk_json_add_string(vo, "command", verify_cmd);
    csilk_json_add_bool(vo, "ok", ok);
    csilk_json_add_number(vo, "exit_code", (double)sres.exit_code);
    csilk_json_add_bool(vo, "timed_out", sres.timed_out);
    csilk_json_add_bool(vo, "cancelled", sres.cancelled);
    csilk_json_add_number(vo, "duration_ms", (double)dt);
    csilk_json_add_string(vo, "stdout", sres.stdout_buf ? sres.stdout_buf : "");
    csilk_json_add_string(vo, "stderr", sres.stderr_buf ? sres.stderr_buf : "");
    if (sres.log_path[0]) {
        csilk_json_add_string(vo, "log_path", sres.log_path);
    }
    coding_shell_result_free(&sres);
    csilk_json_add_object(res, "verify", vo);
}

static void
codex_ops_free(codex_file_op_t* ops, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        free(ops[i].path);
        free(ops[i].move_to);
        lv_free(&ops[i].body);
        free(ops[i].orig_content);
        free(ops[i].new_content);
        free(ops[i].diff);
    }
    free(ops);
}

char*
coding_apply_codex_patch(const ai_tool_context_t* ctx,
                  const char*              patch,
                  bool                     dry_run,
                  bool                     best_effort,
                  const char*              verify_cmd,
                  int                      verify_timeout_ms)
{
    bool       allow_git_write = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    line_vec_t pl = split_lines(patch, NULL);
    size_t     pi = 0;

    while (pi < pl.count && strcmp(pl.lines[pi], "*** Begin Patch") != 0) {
        pi++;
    }
    if (pi >= pl.count) {
        lv_free(&pl);
        return ai_tool_json_error("missing *** Begin Patch marker", 0);
    }
    pi++;

    codex_file_op_t* ops = NULL;
    size_t           op_count = 0;
    size_t           op_cap = 0;
    bool             saw_end = false;
    char             err_buf[512] = {0};

    while (pi < pl.count) {
        const char* line = pl.lines[pi];
        if (strcmp(line, "*** End Patch") == 0) {
            saw_end = true;
            break;
        }
        codex_op_kind_t kind = 0;
        const char*     fpath = NULL;
        if (strncmp(line, "*** Add File: ", 14) == 0) {
            kind = CODEX_OP_ADD;
            fpath = line + 14;
        } else if (strncmp(line, "*** Delete File: ", 17) == 0) {
            kind = CODEX_OP_DELETE;
            fpath = line + 17;
        } else if (strncmp(line, "*** Update File: ", 17) == 0) {
            kind = CODEX_OP_UPDATE;
            fpath = line + 17;
        } else {
            pi++;
            continue;
        }
        if (!fpath || !fpath[0]) {
            snprintf(err_buf, sizeof(err_buf), "empty path in patch directive: %.120s", line);
            lv_free(&pl);
            codex_ops_free(ops, op_count);
            return ai_tool_json_error(err_buf, 0);
        }
        if (op_count == op_cap) {
            size_t           ncap = op_cap == 0 ? 4 : op_cap * 2;
            codex_file_op_t* nops = (codex_file_op_t*)realloc(ops, ncap * sizeof(*ops));
            if (!nops) {
                lv_free(&pl);
                codex_ops_free(ops, op_count);
                return ai_tool_json_error("out of memory parsing patch", 0);
            }
            ops = nops;
            op_cap = ncap;
        }
        codex_file_op_t* op = &ops[op_count++];
        memset(op, 0, sizeof(*op));
        op->kind = kind;
        op->path = strdup(fpath);
        pi++;

        if (kind == CODEX_OP_UPDATE && pi < pl.count &&
            strncmp(pl.lines[pi], "*** Move to: ", 13) == 0) {
            const char* dst = pl.lines[pi] + 13;
            if (dst[0]) {
                op->move_to = strdup(dst);
                op->has_move = true;
            }
            pi++;
        }
        while (pi < pl.count) {
            const char* bl = pl.lines[pi];
            if (strncmp(bl, "*** Add File: ", 14) == 0 ||
                strncmp(bl, "*** Delete File: ", 17) == 0 ||
                strncmp(bl, "*** Update File: ", 17) == 0 ||
                strcmp(bl, "*** End Patch") == 0) {
                break;
            }
            if (kind == CODEX_OP_ADD || kind == CODEX_OP_UPDATE) {
                lv_push(&op->body, bl, strlen(bl));
            }
            pi++;
        }
    }
    lv_free(&pl);

    if (!saw_end) {
        codex_ops_free(ops, op_count);
        return ai_tool_json_error("missing *** End Patch marker", 0);
    }
    if (op_count == 0) {
        codex_ops_free(ops, op_count);
        return ai_tool_json_error("patch contains no file operations", 0);
    }

    /* Phase A: validate paths and compute new contents in memory before touching disk */
    for (size_t i = 0; i < op_count; i++) {
        codex_file_op_t* op = &ops[i];
        err_buf[0] = '\0';
        if (coding_resolve_path_ex(ctx->workspace_root,
                                   (const char* const*)ctx->extra_writable_dirs,
                                   ctx->extra_writable_dir_count,
                                   op->path,
                                   true,
                                   false,
                                   allow_git_write,
                                   op->resolved,
                                   sizeof(op->resolved),
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
            if (best_effort) {
                op->failed = true;
                snprintf(op->error, sizeof(op->error), "%s", err_buf[0] ? err_buf : "invalid write path");
                continue;
            }
            codex_ops_free(ops, op_count);
            return ai_tool_json_error(err_buf[0] ? err_buf : "invalid write path", 0);
        }
        if (op->has_move) {
            if (coding_resolve_path_ex(ctx->workspace_root,
                                       (const char* const*)ctx->extra_writable_dirs,
                                       ctx->extra_writable_dir_count,
                                       op->move_to,
                                       true,
                                       false,
                                       allow_git_write,
                                       op->move_resolved,
                                       sizeof(op->move_resolved),
                                       err_buf,
                                       sizeof(err_buf)) != 0) {
                if (best_effort) {
                    op->failed = true;
                    snprintf(op->error, sizeof(op->error), "%s", err_buf[0] ? err_buf : "invalid move target path");
                    continue;
                }
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(err_buf[0] ? err_buf : "invalid move target path", 0);
            }
        }

        const char* disp = make_relative_display(
            ctx->workspace_root, op->has_move ? op->move_resolved : op->resolved);

        if (op->kind == CODEX_OP_ADD) {
            line_vec_t added_lines = {0};
            for (size_t bi = 0; bi < op->body.count; bi++) {
                const char* bl = op->body.lines[bi];
                if (bl[0] == '+') {
                    lv_push(&added_lines, bl + 1, strlen(bl + 1));
                } else {
                    lv_push(&added_lines, bl, strlen(bl));
                }
            }
            op->orig_content = (access(op->resolved, F_OK) == 0)
                                   ? read_entire_file(op->resolved, 8 * 1024 * 1024, NULL)
                                   : strdup("");
            if (!op->orig_content) {
                op->orig_content = strdup("");
            }
            op->new_content = join_lines(&added_lines, added_lines.count > 0, &op->new_len);
            lv_free(&added_lines);
            op->diff = coding_diff_generate_simple(
                disp, op->orig_content, op->new_content, &op->added, &op->removed);
        } else if (op->kind == CODEX_OP_DELETE) {
            if (access(op->resolved, F_OK) != 0) {
                snprintf(err_buf, sizeof(err_buf), "delete target does not exist: %.200s", op->path);
                if (best_effort) {
                    op->failed = true;
                    snprintf(op->error, sizeof(op->error), "%s", err_buf);
                    continue;
                }
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(err_buf, 0);
            }
            op->orig_content = read_entire_file(op->resolved, 8 * 1024 * 1024, NULL);
            if (!op->orig_content) {
                snprintf(err_buf, sizeof(err_buf), "failed to read delete target: %.200s", op->path);
                if (best_effort) {
                    op->failed = true;
                    snprintf(op->error, sizeof(op->error), "%s", err_buf);
                    continue;
                }
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(err_buf, 0);
            }
            op->new_content = strdup("");
            op->new_len = 0;
            op->diff = coding_diff_generate_simple(disp, op->orig_content, "", &op->added, &op->removed);
        } else if (op->kind == CODEX_OP_UPDATE) {
            if (access(op->resolved, F_OK) != 0) {
                snprintf(err_buf, sizeof(err_buf), "update target does not exist: %.200s", op->path);
                if (best_effort) {
                    op->failed = true;
                    snprintf(op->error, sizeof(op->error), "%s", err_buf);
                    continue;
                }
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(err_buf, 0);
            }
            size_t orig_len = 0;
            op->orig_content = read_entire_file(op->resolved, 8 * 1024 * 1024, &orig_len);
            if (!op->orig_content) {
                snprintf(err_buf, sizeof(err_buf), "failed to read update target: %.200s", op->path);
                if (best_effort) {
                    op->failed = true;
                    snprintf(op->error, sizeof(op->error), "%s", err_buf);
                    continue;
                }
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(err_buf, 0);
            }
            if (buffer_looks_binary(op->orig_content, orig_len)) {
                snprintf(err_buf, sizeof(err_buf), "binary file cannot be patched as text: %.200s", op->path);
                if (best_effort) {
                    op->failed = true;
                    snprintf(op->error, sizeof(op->error), "%s", err_buf);
                    continue;
                }
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(err_buf, 0);
            }
            char* body_text = join_lines(&op->body, op->body.count > 0, NULL);
            int   prc = coding_diff_apply_unified_internal(op->orig_content,
                                               body_text,
                                               &op->new_content,
                                               &op->new_len,
                                               err_buf,
                                               sizeof(err_buf));
            free(body_text);
            if (prc != 0) {
                if (best_effort) {
                    op->failed = true;
                    snprintf(op->error, sizeof(op->error), "%s", err_buf[0] ? err_buf : "patch failed");
                    continue;
                }
                char msg[600];
                snprintf(msg,
                         sizeof(msg),
                         "%.180s: %.360s",
                         op->path,
                         err_buf[0] ? err_buf : "patch failed");
                codex_ops_free(ops, op_count);
                return ai_tool_json_error(msg, 0);
            }
            op->diff = coding_diff_generate_simple(
                disp, op->orig_content, op->new_content, &op->added, &op->removed);
        }
    }

    /* Phase B: commit validated operations (or report preview if dry_run) */
    csilk_json_t* files_arr = csilk_json_array();
    csilk_json_t* applied_arr = csilk_json_array();
    csilk_json_t* failed_arr = csilk_json_array();
    tbuf_t        all_diff = {0};
    int           total_added = 0;
    int           total_removed = 0;
    int           applied_count = 0;
    int           failed_count = 0;

    for (size_t i = 0; i < op_count; i++) {
        codex_file_op_t* op = &ops[i];
        if (op->failed) {
            csilk_json_t* fo = csilk_json_object();
            csilk_json_add_string(fo, "path", op->path ? op->path : "");
            csilk_json_add_string(fo, "error", op->error[0] ? op->error : "patch failed");
            csilk_json_array_append(failed_arr, fo);
            failed_count++;
            continue;
        }
        const char* dest = op->has_move ? op->move_resolved : op->resolved;
        const char* disp = make_relative_display(ctx->workspace_root, dest);
        if (!dry_run) {
            if (op->kind == CODEX_OP_DELETE) {
                if (unlink(op->resolved) != 0) {
                    snprintf(err_buf, sizeof(err_buf), "failed to delete file: %.200s", op->path);
                    if (best_effort) {
                        csilk_json_t* fo = csilk_json_object();
                        csilk_json_add_string(fo, "path", disp);
                        csilk_json_add_string(fo, "error", err_buf);
                        csilk_json_array_append(failed_arr, fo);
                        failed_count++;
                        continue;
                    }
                    csilk_json_free(files_arr);
                    csilk_json_free(applied_arr);
                    csilk_json_free(failed_arr);
                    free(all_diff.data);
                    codex_ops_free(ops, op_count);
                    return ai_tool_json_error(err_buf, 0);
                }
            } else {
                if (ensure_parent_dirs(dest) != 0 ||
                    write_file_atomic(dest, op->new_content, op->new_len) != 0) {
                    snprintf(err_buf, sizeof(err_buf), "failed to write file: %.200s", disp);
                    if (best_effort) {
                        csilk_json_t* fo = csilk_json_object();
                        csilk_json_add_string(fo, "path", disp);
                        csilk_json_add_string(fo, "error", err_buf);
                        csilk_json_array_append(failed_arr, fo);
                        failed_count++;
                        continue;
                    }
                    csilk_json_free(files_arr);
                    csilk_json_free(applied_arr);
                    csilk_json_free(failed_arr);
                    free(all_diff.data);
                    codex_ops_free(ops, op_count);
                    return ai_tool_json_error(err_buf, 0);
                }
                if (op->has_move && strcmp(op->resolved, op->move_resolved) != 0) {
                    (void)unlink(op->resolved);
                }
            }
        }
        csilk_json_array_append(files_arr, csilk_json_string_new(disp));
        csilk_json_array_append(applied_arr, csilk_json_string_new(disp));
        applied_count++;
        total_added += op->added;
        total_removed += op->removed;
        if (op->diff && op->diff[0]) {
            if (!dry_run && ctx->on_file_diff) {
                ctx->on_file_diff(ctx->tool_call_id, disp, op->diff, ctx->callback_udata);
            }
            if (all_diff.len < DIFF_PREVIEW_MAX_BYTES) {
                tb_append(&all_diff, op->diff);
            }
        }
    }

    codex_ops_free(ops, op_count);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", failed_count == 0);
    if (dry_run) {
        csilk_json_add_bool(res, "dry_run", true);
    }
    if (best_effort) {
        csilk_json_add_bool(res, "best_effort", true);
    }
    csilk_json_add_array(res, "files", files_arr);
    csilk_json_add_array(res, "applied_files", applied_arr);
    if (best_effort || failed_count > 0) {
        csilk_json_add_array(res, "failed_files", failed_arr);
    } else {
        csilk_json_free(failed_arr);
    }
    csilk_json_add_number(res, "lines_added", (double)total_added);
    csilk_json_add_number(res, "lines_removed", (double)total_removed);
    csilk_json_add_string(res, "diff", all_diff.data ? all_diff.data : "");
    free(all_diff.data);
    if (!dry_run && verify_cmd && verify_cmd[0] && applied_count > 0 &&
        !(ctx->cancel_token && *ctx->cancel_token)) {
        coding_run_apply_patch_verify(ctx, verify_cmd, verify_timeout_ms, res);
    }
    return ai_tool_json_serialize_free(res);
}

int64_t
coding_rc_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

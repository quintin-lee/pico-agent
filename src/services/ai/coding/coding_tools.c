#include "services/ai/coding/coding_tools.h"
#include "services/ai/coding/coding_bg_proc.h"
#include "services/ai/coding/coding_image.h"
#include "services/ai/coding/coding_local_mcp.h"
#include "services/ai/coding/coding_outline.h"
#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/coding/coding_subagent.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/schema.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define READ_FILE_DEFAULT_MAX_LINES 400
#define READ_FILE_MAX_BYTES 32768
#define READ_FILE_MAX_LINE_BYTES 2048
#define LIST_DIR_DEFAULT_MAX_ENTRIES 150
#define SEARCH_DEFAULT_MAX_RESULTS 50
#define SEARCH_SPILL_MAX_BYTES (512 * 1024)
#define DIFF_PREVIEW_MAX_BYTES 12288

static pthread_mutex_t s_plan_cb_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} tbuf_t;

static void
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

static void
tb_append(tbuf_t* b, const char* s)
{
    if (s) {
        tb_append_n(b, s, strlen(s));
    }
}

static bool
should_skip_dir(const char* name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strcmp(name, ".git") == 0 ||
           strcmp(name, "node_modules") == 0 || strcmp(name, "build") == 0 ||
           strcmp(name, "target") == 0;
}

static char*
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

static int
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

static int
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

static bool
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

static char*
generate_simple_diff(const char* path,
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

static int
apply_unified_diff_hunks(const char* old_text,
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

static char*
replace_substring(const char* src,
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

static const char*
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

/* -------------------------------------------------------------------------- */
/* Tool 1: read_file                                                          */
/* -------------------------------------------------------------------------- */

static int
calc_line_indent(const char* s)
{
    if (!s) {
        return -1;
    }
    int ind = 0;
    for (const char* p = s; *p; p++) {
        if (*p == ' ') {
            ind++;
        } else if (*p == '\t') {
            ind += 4;
        } else if (*p == '\r' || *p == '\n') {
            return -1;
        } else {
            return ind;
        }
    }
    return -1;
}

static bool
is_header_comment_line(const char* s)
{
    if (!s) {
        return false;
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    return (s[0] == '/' && (s[1] == '/' || s[1] == '*')) ||
           s[0] == '*' || s[0] == '#' || s[0] == '@';
}

static bool
is_closing_block_line(const char* s)
{
    if (!s) {
        return false;
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    if (s[0] == '}' || s[0] == ']' || s[0] == ')') {
        return true;
    }
    static const char* const k_kw[] = {"end", "endif", "endfor", "endwhile"};
    for (size_t i = 0; i < sizeof(k_kw) / sizeof(k_kw[0]); i++) {
        size_t len = strlen(k_kw[i]);
        if (strncmp(s, k_kw[i], len) == 0 &&
            (s[len] == '\0' || isspace((unsigned char)s[len]) || s[len] == ';' || s[len] == '\r' ||
             s[len] == '\n')) {
            return true;
        }
    }
    return false;
}

static char*
exec_read_file_indentation(const char*         workspace_root,
                           const char*         resolved,
                           FILE*               fp,
                           int64_t             start_line_fallback,
                           int64_t             limit_fallback,
                           const csilk_json_t* ind_obj)
{
    char**  lines = NULL;
    size_t* lens = NULL;
    size_t  total = 0;
    size_t  cap_arr = 0;
    char*   line = NULL;
    size_t  lcap = 0;
    ssize_t llen = 0;

    while ((llen = getline(&line, &lcap, fp)) >= 0) {
        if (total >= cap_arr) {
            size_t ncap = (cap_arr == 0) ? 256 : cap_arr * 2;
            char** nl = (char**)realloc(lines, ncap * sizeof(char*));
            size_t* nlen = (size_t*)realloc(lens, ncap * sizeof(size_t));
            if (!nl || !nlen) {
                if (nl) lines = nl;
                if (nlen) lens = nlen;
                free(line);
                fclose(fp);
                for (size_t i = 0; i < total; i++) free(lines[i]);
                free(lines);
                free(lens);
                return ai_tool_json_error("out of memory reading file", 0);
            }
            lines = nl;
            lens = nlen;
            cap_arr = ncap;
        }
        lines[total] = (char*)malloc((size_t)llen + 1);
        if (!lines[total]) {
            free(line);
            fclose(fp);
            for (size_t i = 0; i < total; i++) free(lines[i]);
            free(lines);
            free(lens);
            return ai_tool_json_error("out of memory reading file", 0);
        }
        memcpy(lines[total], line, (size_t)llen);
        lines[total][llen] = '\0';
        lens[total] = (size_t)llen;
        total++;
    }
    free(line);
    fclose(fp);

    int64_t anchor = ind_obj ? db_get_int(ind_obj, "anchor_line") : 0;
    if (anchor < 1) {
        anchor = (start_line_fallback >= 1) ? start_line_fallback : 1;
    }
    int64_t max_levels = ind_obj ? db_get_int(ind_obj, "max_levels") : 0;
    const csilk_json_t* isib_node = ind_obj ? csilk_json_get(ind_obj, "include_siblings") : NULL;
    bool include_siblings = isib_node ? csilk_json_as_bool(isib_node, false) : false;
    const csilk_json_t* ihdr_node = ind_obj ? csilk_json_get(ind_obj, "include_header") : NULL;
    bool include_header = ihdr_node ? csilk_json_as_bool(ihdr_node, true) : true;
    int64_t max_lines = ind_obj ? db_get_int(ind_obj, "max_lines") : 0;
    if (max_lines <= 0) {
        max_lines = (limit_fallback > 0) ? limit_fallback : 200;
    }
    if (max_lines > 2000) {
        max_lines = 2000;
    }

    if (total == 0) {
        free(lines);
        free(lens);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_string(res, "path", make_relative_display(workspace_root, resolved));
        csilk_json_add_string(res, "mode", "indentation");
        csilk_json_add_number(res, "anchor_line", 1);
        csilk_json_add_number(res, "start_line", 1);
        csilk_json_add_number(res, "end_line", 0);
        csilk_json_add_number(res, "total_lines", 0);
        csilk_json_add_bool(res, "truncated", false);
        csilk_json_add_string(res, "content", "");
        return ai_tool_json_serialize_free(res);
    }

    if ((size_t)anchor > total) {
        anchor = (int64_t)total;
    }
    size_t a_idx = (size_t)(anchor - 1);

    int anchor_ind = calc_line_indent(lines[a_idx]);
    if (anchor_ind < 0) {
        for (size_t i = a_idx + 1; i < total; i++) {
            int ind = calc_line_indent(lines[i]);
            if (ind >= 0) {
                anchor_ind = ind;
                break;
            }
        }
    }
    if (anchor_ind < 0) {
        for (size_t i = a_idx; i > 0; i--) {
            int ind = calc_line_indent(lines[i - 1]);
            if (ind >= 0) {
                anchor_ind = ind;
                break;
            }
        }
    }
    if (anchor_ind < 0) {
        anchor_ind = 0;
    }

    int target_ind = 0;
    if (max_levels > 0) {
        int     cur_ind = anchor_ind;
        int64_t levels_left = max_levels;
        for (size_t i = a_idx; i > 0 && cur_ind > 0 && levels_left > 0; i--) {
            int ind = calc_line_indent(lines[i - 1]);
            if (ind >= 0 && ind < cur_ind) {
                cur_ind = ind;
                levels_left--;
            }
        }
        target_ind = cur_ind;
    }

    size_t block_start = a_idx;
    if (calc_line_indent(lines[a_idx]) < 0 || calc_line_indent(lines[a_idx]) > target_ind ||
        include_siblings) {
        for (size_t i = a_idx; i > 0; i--) {
            int ind = calc_line_indent(lines[i - 1]);
            if (ind < 0) {
                block_start = i - 1;
                continue;
            }
            if (ind > target_ind || (include_siblings && ind == target_ind)) {
                block_start = i - 1;
                continue;
            }
            if (ind == target_ind) {
                block_start = i - 1;
                break;
            }
            /* ind < target_ind: parent header line; stop before it when max_levels limited */
            block_start = (max_levels > 0) ? block_start : (i - 1);
            break;
        }
    }
    while (block_start < a_idx && calc_line_indent(lines[block_start]) < 0) {
        block_start++;
    }

    if (include_header) {
        int hdr_base_ind = calc_line_indent(lines[block_start]);
        if (hdr_base_ind < 0) {
            hdr_base_ind = target_ind;
        }
        size_t s = block_start;
        while (s > 0) {
            int ind = calc_line_indent(lines[s - 1]);
            if (ind >= 0 && ind <= hdr_base_ind && is_header_comment_line(lines[s - 1])) {
                s--;
            } else {
                break;
            }
        }
        block_start = s;
    }

    size_t block_end = a_idx;
    for (size_t i = a_idx; i + 1 < total; i++) {
        int ni = calc_line_indent(lines[i + 1]);
        if (ni < 0 || ni > target_ind) {
            block_end = i + 1;
            continue;
        }
        if (ni == target_ind) {
            if (include_siblings) {
                block_end = i + 1;
                continue;
            }
            if (is_closing_block_line(lines[i + 1])) {
                block_end = i + 1;
            }
            break;
        }
        break;
    }
    while (block_end > a_idx && calc_line_indent(lines[block_end]) < 0) {
        block_end--;
    }

    bool truncated = false;
    size_t win_start = block_start;
    size_t win_end = block_end;
    if ((int64_t)(win_end - win_start + 1) > max_lines) {
        truncated = true;
        size_t span = (size_t)max_lines;
        if (a_idx - win_start < span) {
            win_end = win_start + span - 1;
        } else {
            size_t half = span / 2;
            win_start = (a_idx > half) ? (a_idx - half) : 0;
            win_end = win_start + span - 1;
            if (win_end >= total) {
                win_end = total - 1;
                win_start = (win_end + 1 > span) ? (win_end + 1 - span) : 0;
            }
        }
    }

    tbuf_t  out = {0};
    int64_t first_out = 0;
    int64_t last_out = 0;
    for (size_t i = win_start; i <= win_end; i++) {
        if (out.len >= READ_FILE_MAX_BYTES) {
            truncated = true;
            break;
        }
        int64_t line_no = (int64_t)(i + 1);
        char    prefix[32];
        snprintf(prefix, sizeof(prefix), "%lld: ", (long long)line_no);
        tb_append(&out, prefix);
        if (lens[i] > READ_FILE_MAX_LINE_BYTES) {
            size_t cut = READ_FILE_MAX_LINE_BYTES;
            while (cut > 0 && ((unsigned char)lines[i][cut] & 0xC0) == 0x80) {
                cut--;
            }
            tb_append_n(&out, lines[i], cut);
            char note[64];
            snprintf(note, sizeof(note), " ... [line truncated, %zu bytes total]\n", lens[i]);
            tb_append(&out, note);
            truncated = true;
        } else {
            tb_append_n(&out, lines[i], lens[i]);
            if (lens[i] == 0 || lines[i][lens[i] - 1] != '\n') {
                tb_append_n(&out, "\n", 1);
            }
        }
        if (first_out == 0) {
            first_out = line_no;
        }
        last_out = line_no;
    }

    for (size_t i = 0; i < total; i++) {
        free(lines[i]);
    }
    free(lines);
    free(lens);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "path", make_relative_display(workspace_root, resolved));
    csilk_json_add_string(res, "mode", "indentation");
    csilk_json_add_number(res, "anchor_line", (double)anchor);
    csilk_json_add_number(res, "start_line", (double)(first_out > 0 ? first_out : anchor));
    csilk_json_add_number(res, "end_line", (double)last_out);
    csilk_json_add_number(res, "total_lines", (double)total);
    csilk_json_add_bool(res, "truncated", truncated);
    csilk_json_add_string(res, "content", out.data ? out.data : "");
    free(out.data);
    return ai_tool_json_serialize_free(res);
}

typedef struct {
    int64_t start;
    int64_t end;
} line_range_t;

static char*
exec_read_file_ranges(const char*         workspace_root,
                      const char*         resolved,
                      FILE*               fp,
                      const csilk_json_t* ranges_arr)
{
    size_t       rcnt = csilk_json_array_size(ranges_arr);
    line_range_t ranges[16];
    size_t       valid_n = 0;
    for (size_t i = 0; i < rcnt && valid_n < 16; i++) {
        const csilk_json_t* r = csilk_json_array_get(ranges_arr, i);
        if (!r || !csilk_json_is_array(r) || csilk_json_array_size(r) < 2) {
            continue;
        }
        int64_t s = (int64_t)csilk_json_int_value(csilk_json_array_get(r, 0));
        int64_t e = (int64_t)csilk_json_int_value(csilk_json_array_get(r, 1));
        if (s < 1) {
            s = 1;
        }
        if (e < s) {
            continue;
        }
        ranges[valid_n].start = s;
        ranges[valid_n].end = e;
        valid_n++;
    }
    if (valid_n == 0) {
        fclose(fp);
        return ai_tool_json_error("ranges must contain [start_line, end_line] pairs with 1 <= start <= end", 0);
    }

    char**  lines = NULL;
    size_t* lens = NULL;
    size_t  total = 0;
    size_t  cap_arr = 0;
    char*   line = NULL;
    size_t  lcap = 0;
    ssize_t llen = 0;
    while ((llen = getline(&line, &lcap, fp)) >= 0) {
        if (total >= cap_arr) {
            size_t  ncap = (cap_arr == 0) ? 256 : cap_arr * 2;
            char**  nl = (char**)realloc(lines, ncap * sizeof(char*));
            size_t* nlen = (size_t*)realloc(lens, ncap * sizeof(size_t));
            if (!nl || !nlen) {
                if (nl) lines = nl;
                if (nlen) lens = nlen;
                free(line);
                fclose(fp);
                for (size_t i = 0; i < total; i++) free(lines[i]);
                free(lines);
                free(lens);
                return ai_tool_json_error("out of memory reading file", 0);
            }
            lines = nl;
            lens = nlen;
            cap_arr = ncap;
        }
        lines[total] = (char*)malloc((size_t)llen + 1);
        if (!lines[total]) {
            free(line);
            fclose(fp);
            for (size_t i = 0; i < total; i++) free(lines[i]);
            free(lines);
            free(lens);
            return ai_tool_json_error("out of memory reading file", 0);
        }
        memcpy(lines[total], line, (size_t)llen);
        lines[total][llen] = '\0';
        lens[total] = (size_t)llen;
        total++;
    }
    free(line);
    fclose(fp);

    /* Sort ranges by start_line */
    for (size_t i = 0; i + 1 < valid_n; i++) {
        for (size_t j = i + 1; j < valid_n; j++) {
            if (ranges[j].start < ranges[i].start) {
                line_range_t tmp = ranges[i];
                ranges[i] = ranges[j];
                ranges[j] = tmp;
            }
        }
    }

    tbuf_t  out = {0};
    int     emitted_lines = 0;
    int     ranges_returned = 0;
    bool    truncated = false;
    for (size_t r = 0; r < valid_n; r++) {
        if (ranges[r].start > (int64_t)total) {
            continue;
        }
        if (emitted_lines >= 2000 || out.len >= READ_FILE_MAX_BYTES) {
            truncated = true;
            break;
        }
        int64_t s = ranges[r].start;
        int64_t e = ranges[r].end;
        if (e > (int64_t)total) {
            e = (int64_t)total;
        }
        char hdr[64];
        snprintf(hdr, sizeof(hdr), "--- lines %lld-%lld ---\n", (long long)s, (long long)e);
        tb_append(&out, hdr);
        ranges_returned++;
        for (int64_t ln = s; ln <= e; ln++) {
            if (emitted_lines >= 2000 || out.len >= READ_FILE_MAX_BYTES) {
                truncated = true;
                break;
            }
            size_t idx = (size_t)(ln - 1);
            char   prefix[32];
            snprintf(prefix, sizeof(prefix), "%lld: ", (long long)ln);
            tb_append(&out, prefix);
            if (lens[idx] > READ_FILE_MAX_LINE_BYTES) {
                size_t cut = READ_FILE_MAX_LINE_BYTES;
                while (cut > 0 && ((unsigned char)lines[idx][cut] & 0xC0) == 0x80) {
                    cut--;
                }
                tb_append_n(&out, lines[idx], cut);
                char note[64];
                snprintf(note, sizeof(note), " ... [line truncated, %zu bytes total]\n", lens[idx]);
                tb_append(&out, note);
                truncated = true;
            } else {
                tb_append_n(&out, lines[idx], lens[idx]);
                if (lens[idx] == 0 || lines[idx][lens[idx] - 1] != '\n') {
                    tb_append_n(&out, "\n", 1);
                }
            }
            emitted_lines++;
        }
    }

    for (size_t i = 0; i < total; i++) {
        free(lines[i]);
    }
    free(lines);
    free(lens);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "path", make_relative_display(workspace_root, resolved));
    csilk_json_add_string(res, "mode", "ranges");
    csilk_json_add_number(res, "ranges_returned", (double)ranges_returned);
    csilk_json_add_number(res, "total_lines", (double)total);
    csilk_json_add_bool(res, "truncated", truncated);
    csilk_json_add_string(res, "content", out.data ? out.data : "");
    free(out.data);
    return ai_tool_json_serialize_free(res);
}

static char*
exec_read_file(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* rel_path = csilk_json_get_string(args, "path");
    const char* mode = csilk_json_get_string(args, "mode");
    if (!rel_path || !rel_path[0]) {
        return ai_tool_json_error("path is required", 0);
    }
    int64_t start_line = db_get_int(args, "start_line");
    int64_t end_line = db_get_int(args, "end_line");
    int64_t limit_arg = db_get_int(args, "limit");
    if (start_line < 1) {
        int64_t offset = db_get_int(args, "offset");
        start_line = (offset >= 1) ? offset : 1;
    }
    if (end_line < start_line && limit_arg > 0) {
        end_line = start_line + limit_arg - 1;
    }

    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               rel_path,
                               false,
                               allow_outside,
                               false,
                               resolved,
                               sizeof(resolved),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid path", 0);
    }

    struct stat st;
    if (stat(resolved, &st) != 0 || !S_ISREG(st.st_mode)) {
        return ai_tool_json_error("file does not exist or is not a regular file", 0);
    }
    if (st.st_size > 16 * 1024 * 1024) {
        return ai_tool_json_error("file exceeds 16MB limit", 0);
    }

    FILE* fp = fopen(resolved, "rb");
    if (!fp) {
        return ai_tool_json_error("failed to open file", 0);
    }

    char   peek[8192];
    size_t pn = fread(peek, 1, sizeof(peek), fp);
    if (buffer_looks_binary(peek, pn)) {
        fclose(fp);
        return ai_tool_json_error("file appears to be binary; use shell_exec or view_image instead", 0);
    }
    if (fseeko(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return ai_tool_json_error("failed to rewind file", 0);
    }

    const csilk_json_t* ranges_arr = csilk_json_get_array(args, "ranges");
    if (ranges_arr && csilk_json_is_array(ranges_arr) && csilk_json_array_size(ranges_arr) > 0) {
        return exec_read_file_ranges(ctx->workspace_root, resolved, fp, ranges_arr);
    }

    if (mode && strcasecmp(mode, "indentation") == 0) {
        const csilk_json_t* ind_obj = csilk_json_get_object(args, "indentation");
        return exec_read_file_indentation(
            ctx->workspace_root, resolved, fp, start_line, limit_arg, ind_obj);
    }

    tbuf_t  out = {0};
    char*   line = NULL;
    size_t  cap = 0;
    ssize_t len = 0;
    int64_t line_no = 0;
    int64_t first_out = 0;
    int64_t last_out = 0;
    bool    truncated = false;
    int64_t max_lines = (end_line >= start_line) ? (end_line - start_line + 1) : READ_FILE_DEFAULT_MAX_LINES;
    if (max_lines > 2000) {
        max_lines = 2000;
    }
    int64_t eff_end = start_line + max_lines - 1;

    while ((len = getline(&line, &cap, fp)) >= 0) {
        line_no++;
        if (line_no < start_line) {
            continue;
        }
        if (line_no > eff_end) {
            truncated = true;
            continue;
        }
        if (out.len >= READ_FILE_MAX_BYTES) {
            truncated = true;
            continue;
        }
        char prefix[32];
        snprintf(prefix, sizeof(prefix), "%lld: ", (long long)line_no);
        tb_append(&out, prefix);
        if ((size_t)len > READ_FILE_MAX_LINE_BYTES) {
            size_t cut = READ_FILE_MAX_LINE_BYTES;
            while (cut > 0 && ((unsigned char)line[cut] & 0xC0) == 0x80) {
                cut--;
            }
            tb_append_n(&out, line, cut);
            char note[64];
            snprintf(note, sizeof(note), " ... [line truncated, %zd bytes total]\n", len);
            tb_append(&out, note);
            truncated = true;
        } else {
            tb_append_n(&out, line, (size_t)len);
            if (len == 0 || line[len - 1] != '\n') {
                tb_append_n(&out, "\n", 1);
            }
        }
        if (first_out == 0) {
            first_out = line_no;
        }
        last_out = line_no;
    }
    free(line);
    fclose(fp);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "path", make_relative_display(ctx->workspace_root, resolved));
    csilk_json_add_number(res, "start_line", (double)(first_out > 0 ? first_out : start_line));
    csilk_json_add_number(res, "end_line", (double)last_out);
    csilk_json_add_number(res, "total_lines", (double)line_no);
    csilk_json_add_bool(res, "truncated", truncated);
    csilk_json_add_string(res, "content", out.data ? out.data : "");
    free(out.data);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 2: list_dir                                                           */
/* -------------------------------------------------------------------------- */

static void
list_dir_walk_paged(const char*   root_real,
                    const char*   dir_path,
                    int           depth,
                    int           max_depth,
                    int           offset,
                    int           limit,
                    int           walk_cap,
                    int*          seen,
                    int*          emitted,
                    bool*         truncated,
                    csilk_json_t* entries)
{
    if (depth > max_depth || *seen >= walk_cap) {
        if (depth <= max_depth && *seen >= walk_cap) {
            *truncated = true;
        }
        return;
    }
    struct dirent** namelist = NULL;
    int             n = scandir(dir_path, &namelist, NULL, alphasort);
    if (n < 0) {
        return;
    }
    for (int i = 0; i < n; i++) {
        struct dirent* ent = namelist[i];
        if (!should_skip_dir(ent->d_name)) {
            if (*seen >= walk_cap) {
                *truncated = true;
            } else {
                char full[PATH_MAX];
                if (snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name) < (int)sizeof(full)) {
                    struct stat st;
                    if (lstat(full, &st) == 0) {
                        (*seen)++;
                        if (*seen >= offset && *emitted < limit) {
                            csilk_json_t* obj = csilk_json_object();
                            csilk_json_add_string(obj, "path", make_relative_display(root_real, full));
                            if (S_ISDIR(st.st_mode)) {
                                csilk_json_add_string(obj, "type", "dir");
                                csilk_json_add_number(obj, "size", 0);
                            } else {
                                csilk_json_add_string(obj, "type", S_ISLNK(st.st_mode) ? "symlink" : "file");
                                csilk_json_add_number(obj, "size", (double)st.st_size);
                            }
                            csilk_json_array_append(entries, obj);
                            (*emitted)++;
                        }
                        if (S_ISDIR(st.st_mode) && depth < max_depth) {
                            list_dir_walk_paged(root_real,
                                                full,
                                                depth + 1,
                                                max_depth,
                                                offset,
                                                limit,
                                                walk_cap,
                                                seen,
                                                emitted,
                                                truncated,
                                                entries);
                        }
                    }
                }
            }
        }
        free(ent);
    }
    free(namelist);
}

static char*
exec_list_dir(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* rel_path = csilk_json_get_string(args, "path");
    int         max_depth = (int)db_get_int(args, "max_depth");
    if (max_depth <= 0) {
        max_depth = (int)db_get_int(args, "depth");
    }
    int         max_entries = (int)db_get_int(args, "max_entries");
    if (max_entries <= 0) {
        max_entries = (int)db_get_int(args, "limit");
    }
    int         offset = (int)db_get_int(args, "offset");
    if (offset < 1) {
        offset = 1;
    }
    if (max_depth <= 0) {
        max_depth = 2;
    }
    if (max_depth > 4) {
        max_depth = 4;
    }
    if (max_entries <= 0) {
        max_entries = LIST_DIR_DEFAULT_MAX_ENTRIES;
    }
    if (max_entries > 400) {
        max_entries = 400;
    }

    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               (rel_path && rel_path[0]) ? rel_path : ".",
                               false,
                               allow_outside,
                               false,
                               resolved,
                               sizeof(resolved),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid path", 0);
    }

    struct stat st;
    if (stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return ai_tool_json_error("path is not a directory", 0);
    }

    csilk_json_t* entries = csilk_json_array();
    int           seen = 0;
    int           emitted = 0;
    bool          truncated = false;
    int           walk_cap = 2000;
    list_dir_walk_paged(ctx->workspace_root,
                        resolved,
                        1,
                        max_depth,
                        offset,
                        max_entries,
                        walk_cap,
                        &seen,
                        &emitted,
                        &truncated,
                        entries);
    bool has_more = (seen >= offset + max_entries) || truncated;

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "path", make_relative_display(ctx->workspace_root, resolved));
    csilk_json_add_array(res, "entries", entries);
    csilk_json_add_number(res, "offset", (double)offset);
    csilk_json_add_number(res, "limit", (double)max_entries);
    csilk_json_add_number(res, "total_entries", (double)seen);
    csilk_json_add_bool(res, "has_more", has_more);
    csilk_json_add_bool(res, "truncated", has_more);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 3: search_files                                                       */
/* -------------------------------------------------------------------------- */

static bool
line_matches_search(const char* line, const char* pattern, bool case_insensitive)
{
    if (case_insensitive) {
        return strcasestr(line, pattern) != NULL;
    }
    return strstr(line, pattern) != NULL;
}

enum {
    SEARCH_MODE_CONTENT = 0,
    SEARCH_MODE_FILES = 1,
    SEARCH_MODE_COUNT = 2,
};

static void
search_fallback_walk(const char*   root_real,
                     const char*   dir_path,
                     const char*   pattern,
                     bool          case_insensitive,
                     int           search_mode,
                     int           depth,
                     int           max_results,
                     int*          found,
                     int*          total_matches,
                     bool*         truncated,
                     csilk_json_t* matches)
{
    if (depth > 8 || *found >= max_results) {
        return;
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (should_skip_dir(ent->d_name)) {
            continue;
        }
        if (*found >= max_results) {
            *truncated = true;
            break;
        }
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name) >= (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (lstat(full, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            search_fallback_walk(root_real,
                                 full,
                                 pattern,
                                 case_insensitive,
                                 search_mode,
                                 depth + 1,
                                 max_results,
                                 found,
                                 total_matches,
                                 truncated,
                                 matches);
            continue;
        }
        if (!S_ISREG(st.st_mode) || st.st_size > 2 * 1024 * 1024) {
            continue;
        }
        FILE* fp = fopen(full, "rb");
        if (!fp) {
            continue;
        }
        char*   line = NULL;
        size_t  cap = 0;
        ssize_t len = 0;
        int     line_no = 0;
        int     file_hits = 0;
        bool    is_bin = false;
        while ((len = getline(&line, &cap, fp)) >= 0) {
            line_no++;
            if (memchr(line, '\0', (size_t)len) != NULL) {
                is_bin = true;
                break; /* skip binary */
            }
            if (line_matches_search(line, pattern, case_insensitive)) {
                if (search_mode == SEARCH_MODE_COUNT) {
                    file_hits++;
                    continue;
                }
                if (*found >= max_results) {
                    *truncated = true;
                    break;
                }
                if (len > 0 && line[len - 1] == '\n') {
                    line[len - 1] = '\0';
                }
                if (strlen(line) > 300) {
                    line[300] = '\0';
                }
                csilk_json_t* m = csilk_json_object();
                csilk_json_add_string(m, "file", make_relative_display(root_real, full));
                csilk_json_add_number(
                    m, "line", search_mode == SEARCH_MODE_FILES ? 0.0 : (double)line_no);
                csilk_json_add_string(m, "text", search_mode == SEARCH_MODE_FILES ? "" : line);
                csilk_json_array_append(matches, m);
                (*found)++;
                if (total_matches) {
                    (*total_matches)++;
                }
                if (search_mode == SEARCH_MODE_FILES) {
                    break;
                }
            }
        }
        if (!is_bin && search_mode == SEARCH_MODE_COUNT && file_hits > 0) {
            if (*found >= max_results) {
                *truncated = true;
            } else {
                csilk_json_t* m = csilk_json_object();
                csilk_json_add_string(m, "file", make_relative_display(root_real, full));
                csilk_json_add_number(m, "count", (double)file_hits);
                csilk_json_array_append(matches, m);
                (*found)++;
                if (total_matches) {
                    *total_matches += file_hits;
                }
            }
        }
        free(line);
        fclose(fp);
    }
    closedir(d);
}

static bool
parse_rg_line(char* line, char** out_file, int* out_line, const char** out_text)
{
    if (!line || !line[0] || strcmp(line, "--") == 0) {
        return false;
    }
    char* p = line;
    while (*p) {
        if ((*p == ':' || *p == '-') && isdigit((unsigned char)p[1])) {
            char* num_start = p + 1;
            char* num_end = num_start;
            while (isdigit((unsigned char)*num_end)) {
                num_end++;
            }
            if (*num_end == *p) {
                *p = '\0';
                *num_end = '\0';
                int ln = atoi(num_start);
                if (ln > 0) {
                    *out_file = line;
                    *out_line = ln;
                    *out_text = num_end + 1;
                    return true;
                }
                *p = ':';
                *num_end = ':';
            }
        }
        p++;
    }
    return false;
}

static void
spill_write_all(int fd, const char* data, size_t len)
{
    size_t off = 0;
    while (fd >= 0 && off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        off += (size_t)w;
    }
}

static bool
parse_rg_count_line(char* line, char** out_file, int* out_count)
{
    if (!line || !line[0]) {
        return false;
    }
    char* colon = strrchr(line, ':');
    if (!colon || colon == line || !isdigit((unsigned char)colon[1])) {
        return false;
    }
    char* end = NULL;
    long  v = strtol(colon + 1, &end, 10);
    if (!end || *end != '\0' || v < 0) {
        return false;
    }
    *colon = '\0';
    *out_file = line;
    *out_count = (int)v;
    return true;
}

static char*
exec_search_files(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* pattern = csilk_json_get_string(args, "pattern");
    const char* rel_path = csilk_json_get_string(args, "path");
    const char* glob = csilk_json_get_string(args, "glob");
    bool        case_insensitive = csilk_json_as_bool(csilk_json_get(args, "case_insensitive"), false);
    bool        literal = csilk_json_as_bool(csilk_json_get(args, "literal"), false);
    bool        files_only = csilk_json_as_bool(csilk_json_get(args, "files_only"), false);
    bool        multiline = csilk_json_as_bool(csilk_json_get(args, "multiline"), false);
    const char* output_mode_raw = csilk_json_get_string(args, "output_mode");
    int         search_mode = SEARCH_MODE_CONTENT;
    const char* output_mode_label = "content";
    if (output_mode_raw && output_mode_raw[0]) {
        if (strcasecmp(output_mode_raw, "files_with_matches") == 0 ||
            strcasecmp(output_mode_raw, "files") == 0) {
            search_mode = SEARCH_MODE_FILES;
            output_mode_label = "files_with_matches";
        } else if (strcasecmp(output_mode_raw, "count") == 0) {
            search_mode = SEARCH_MODE_COUNT;
            output_mode_label = "count";
        }
    } else if (files_only) {
        search_mode = SEARCH_MODE_FILES;
        output_mode_label = "files_with_matches";
    }
    int         context_lines = (int)db_get_int(args, "context_lines");
    int         max_results = (int)db_get_int(args, "max_results");
    int         offset = (int)db_get_int(args, "offset");
    const char* sort_by_raw = csilk_json_get_string(args, "sort_by");
    bool        sort_mtime = (sort_by_raw && strcasecmp(sort_by_raw, "mtime") == 0);
    const char* sort_by_label = sort_mtime ? "mtime" : "path";
    if (!pattern || !pattern[0]) {
        return ai_tool_json_error("pattern is required", 0);
    }
    if (offset < 0) {
        offset = 0;
    }
    if (context_lines < 0) {
        context_lines = 0;
    }
    if (context_lines > 5) {
        context_lines = 5;
    }
    if (max_results <= 0) {
        max_results = SEARCH_DEFAULT_MAX_RESULTS;
    }
    if (max_results > 200) {
        max_results = 200;
    }

    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               (rel_path && rel_path[0]) ? rel_path : ".",
                               false,
                               allow_outside,
                               false,
                               resolved,
                               sizeof(resolved),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid path", 0);
    }

    csilk_json_t* matches = csilk_json_array();
    bool          truncated = false;
    bool          used_rg = false;
    int           total_matches = 0;
    char          spill_path[256] = {0};

    int out_pipe[2] = {-1, -1};
    if (pipe(out_pipe) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            close(out_pipe[0]);
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) {
                    close(devnull);
                }
            }
            dup2(out_pipe[1], STDOUT_FILENO);
            close(out_pipe[1]);

            char        ctx_arg[16];
            snprintf(ctx_arg, sizeof(ctx_arg), "%d", context_lines);
            const char* argv[36];
            int         idx = 0;
            argv[idx++] = "rg";
            argv[idx++] = "--no-heading";
            argv[idx++] = "--color";
            argv[idx++] = "never";
            if (sort_mtime) {
                argv[idx++] = "--sortr";
                argv[idx++] = "modified";
            }
            if (multiline) {
                argv[idx++] = "-U";
                argv[idx++] = "--multiline-dotall";
            }
            if (search_mode == SEARCH_MODE_FILES) {
                argv[idx++] = "--files-with-matches";
            } else if (search_mode == SEARCH_MODE_COUNT) {
                argv[idx++] = "--count";
            } else {
                argv[idx++] = "--with-filename";
                argv[idx++] = "--line-number";
                if (context_lines > 0) {
                    argv[idx++] = "-C";
                    argv[idx++] = ctx_arg;
                }
            }
            if (case_insensitive) {
                argv[idx++] = "-i";
            }
            if (literal) {
                argv[idx++] = "-F";
            }
            argv[idx++] = "--glob";
            argv[idx++] = "!.git";
            argv[idx++] = "--glob";
            argv[idx++] = "!node_modules";
            if (glob && glob[0]) {
                argv[idx++] = "--glob";
                argv[idx++] = glob;
            }
            argv[idx++] = "--";
            argv[idx++] = pattern;
            argv[idx++] = resolved;
            argv[idx] = NULL;
            execvp("rg", (char* const*)argv);
            _exit(127);
        }
        close(out_pipe[1]);
        if (pid > 0) {
            tbuf_t spill_preview = {0};
            int    spill_fd = -1;
            size_t spill_bytes = 0;
            bool   killed_rg = false;

            FILE* fp = fdopen(out_pipe[0], "r");
            if (fp) {
                char*   line = NULL;
                size_t  cap = 0;
                ssize_t len = 0;
                int     found = 0;
                int     skipped = 0;
                tbuf_t  spill_line = {0};
                while ((len = getline(&line, &cap, fp)) >= 0) {
                    if (len > 0 && line[len - 1] == '\n') {
                        line[len - 1] = '\0';
                        len--;
                    }
                    if (!line[0]) {
                        continue;
                    }
                    if (truncated) {
                        if (spill_fd >= 0 && spill_bytes < SEARCH_SPILL_MAX_BYTES) {
                            size_t wlen = (size_t)len;
                            if (wlen > SEARCH_SPILL_MAX_BYTES - spill_bytes) {
                                wlen = SEARCH_SPILL_MAX_BYTES - spill_bytes;
                            }
                            spill_write_all(spill_fd, line, wlen);
                            spill_write_all(spill_fd, "\n", 1);
                            spill_bytes += wlen + 1;
                        }
                        if (spill_bytes >= SEARCH_SPILL_MAX_BYTES) {
                            kill(pid, SIGTERM);
                            killed_rg = true;
                            break;
                        }
                        continue;
                    }
                    spill_line.len = 0;
                    if (search_mode == SEARCH_MODE_FILES) {
                        if (skipped < offset) {
                            skipped++;
                            continue;
                        }
                        const char* rel = make_relative_display(ctx->workspace_root, line);
                        if (found >= max_results) {
                            tb_append(&spill_line, rel);
                            tb_append_n(&spill_line, "\n", 1);
                            truncated = true;
                        } else {
                            csilk_json_t* m = csilk_json_object();
                            csilk_json_add_string(m, "file", rel);
                            csilk_json_add_number(m, "line", 0.0);
                            csilk_json_add_string(m, "text", "");
                            csilk_json_array_append(matches, m);
                            if (spill_preview.len < SEARCH_SPILL_MAX_BYTES) {
                                tb_append(&spill_preview, rel);
                                tb_append_n(&spill_preview, "\n", 1);
                            }
                            found++;
                            continue;
                        }
                    } else if (search_mode == SEARCH_MODE_COUNT) {
                        char* fpath = NULL;
                        int   cnt = 0;
                        if (!parse_rg_count_line(line, &fpath, &cnt)) {
                            continue;
                        }
                        total_matches += cnt;
                        if (skipped < offset) {
                            skipped++;
                            continue;
                        }
                        const char* rel = make_relative_display(ctx->workspace_root, fpath);
                        char        sbuf[PATH_MAX + 32];
                        int         sn = snprintf(sbuf, sizeof(sbuf), "%s:%d\n", rel, cnt);
                        if (found >= max_results) {
                            if (sn > 0) {
                                tb_append_n(&spill_line, sbuf, (size_t)sn);
                            }
                            truncated = true;
                        } else {
                            csilk_json_t* m = csilk_json_object();
                            csilk_json_add_string(m, "file", rel);
                            csilk_json_add_number(m, "count", (double)cnt);
                            csilk_json_array_append(matches, m);
                            if (spill_preview.len < SEARCH_SPILL_MAX_BYTES && sn > 0) {
                                tb_append_n(&spill_preview, sbuf, (size_t)sn);
                            }
                            found++;
                            continue;
                        }
                    } else {
                        char*       fpath = NULL;
                        int         ln = 0;
                        const char* txt = NULL;
                        if (!parse_rg_line(line, &fpath, &ln, &txt)) {
                            continue;
                        }
                        if (skipped < offset) {
                            skipped++;
                            continue;
                        }
                        const char* rel = make_relative_display(ctx->workspace_root, fpath);
                        char        hdr[PATH_MAX + 32];
                        int         hn = snprintf(hdr, sizeof(hdr), "%s:%d:", rel, ln);
                        if (found >= max_results) {
                            if (hn > 0) {
                                tb_append_n(&spill_line, hdr, (size_t)hn);
                            }
                            tb_append(&spill_line, txt);
                            tb_append_n(&spill_line, "\n", 1);
                            truncated = true;
                        } else {
                            char txt_buf[304];
                            snprintf(txt_buf, sizeof(txt_buf), "%s", txt);
                            csilk_json_t* m = csilk_json_object();
                            csilk_json_add_string(m, "file", rel);
                            csilk_json_add_number(m, "line", (double)ln);
                            csilk_json_add_string(m, "text", txt_buf);
                            csilk_json_array_append(matches, m);
                            if (spill_preview.len < SEARCH_SPILL_MAX_BYTES) {
                                if (hn > 0) {
                                    tb_append_n(&spill_preview, hdr, (size_t)hn);
                                }
                                tb_append(&spill_preview, txt);
                                tb_append_n(&spill_preview, "\n", 1);
                            }
                            found++;
                            continue;
                        }
                    }
                    if (truncated && spill_fd < 0) {
                        snprintf(spill_path, sizeof(spill_path), "/tmp/pico-agent-search-XXXXXX");
                        spill_fd = mkstemp(spill_path);
                        if (spill_fd >= 0) {
                            if (spill_preview.data && spill_preview.len > 0) {
                                spill_write_all(spill_fd, spill_preview.data, spill_preview.len);
                                spill_bytes += spill_preview.len;
                            }
                            if (spill_bytes < SEARCH_SPILL_MAX_BYTES && spill_line.data &&
                                spill_line.len > 0) {
                                spill_write_all(spill_fd, spill_line.data, spill_line.len);
                                spill_bytes += spill_line.len;
                            }
                        } else {
                            spill_path[0] = '\0';
                        }
                    }
                }
                free(spill_line.data);
                free(line);
                fclose(fp);
            } else {
                close(out_pipe[0]);
            }
            if (spill_fd >= 0) {
                close(spill_fd);
            }
            free(spill_preview.data);

            int status = 0;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            if (killed_rg ||
                (WIFEXITED(status) && (WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 1))) {
                used_rg = true;
            }
        } else {
            close(out_pipe[0]);
        }
    }

    if (!used_rg) {
        if (spill_path[0]) {
            unlink(spill_path);
            spill_path[0] = '\0';
        }
        csilk_json_free(matches);
        matches = csilk_json_array();
        total_matches = 0;
        int found = 0;
        search_fallback_walk(ctx->workspace_root,
                             resolved,
                             pattern,
                             case_insensitive,
                             search_mode,
                             1,
                             max_results,
                             &found,
                             &total_matches,
                             &truncated,
                             matches);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "pattern", pattern);
    csilk_json_add_string(res, "output_mode", output_mode_label);
    csilk_json_add_string(res, "sort_by", sort_by_label);
    if (search_mode == SEARCH_MODE_COUNT) {
        csilk_json_add_number(res, "total_matches", (double)total_matches);
    }
    csilk_json_add_array(res, "matches", matches);
    csilk_json_add_bool(res, "truncated", truncated);
    if (truncated && spill_path[0]) {
        csilk_json_add_string(res, "spill_path", spill_path);
        csilk_json_add_string(
            res,
            "hint",
            "Full matches saved to spill_path; inspect with read_file or narrow search_files.");
    }
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 4: apply_patch                                                        */
/* -------------------------------------------------------------------------- */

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

static int64_t rc_now_ms(void);

static void
run_apply_patch_verify(const ai_tool_context_t* ctx,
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
    int64_t t0 = rc_now_ms();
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
    int64_t dt = rc_now_ms() - t0;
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

static char*
apply_codex_patch(const ai_tool_context_t* ctx,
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
            op->diff = generate_simple_diff(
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
            op->diff = generate_simple_diff(disp, op->orig_content, "", &op->added, &op->removed);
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
            int   prc = apply_unified_diff_hunks(op->orig_content,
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
            op->diff = generate_simple_diff(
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
        run_apply_patch_verify(ctx, verify_cmd, verify_timeout_ms, res);
    }
    return ai_tool_json_serialize_free(res);
}

static char*
exec_apply_patch(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    if (ctx->sandbox_mode == AI_SANDBOX_READ_ONLY) {
        return ai_tool_json_error("sandbox_mode is read-only; apply_patch is blocked", 0);
    }
    bool        dry_run = csilk_json_as_bool(csilk_json_get(args, "dry_run"), false);
    bool        best_effort = csilk_json_as_bool(csilk_json_get(args, "best_effort"), false);
    const char* verify_cmd = csilk_json_get_string(args, "verify");
    int         verify_timeout_ms = (int)db_get_int(args, "verify_timeout_ms");
    const char* patch = csilk_json_get_string(args, "patch");
    if (patch && strstr(patch, "*** Begin Patch") != NULL) {
        return apply_codex_patch(ctx, patch, dry_run, best_effort, verify_cmd, verify_timeout_ms);
    }

    const char* rel_path = csilk_json_get_string(args, "path");
    if (!rel_path || !rel_path[0]) {
        return ai_tool_json_error("path is required (unless using *** Begin Patch format)", 0);
    }

    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_git_write = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               rel_path,
                               true,
                               false,
                               allow_git_write,
                               resolved,
                               sizeof(resolved),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid write path", 0);
    }

    bool do_delete = csilk_json_as_bool(csilk_json_get(args, "delete"), false);
    if (do_delete) {
        struct stat st;
        if (stat(resolved, &st) != 0 || !S_ISREG(st.st_mode)) {
            return ai_tool_json_error("delete target does not exist or is not a regular file", 0);
        }
        char* orig_content = read_entire_file(resolved, 8 * 1024 * 1024, NULL);
        if (!orig_content) {
            orig_content = strdup("");
        }
        if (!dry_run && unlink(resolved) != 0) {
            free(orig_content);
            return ai_tool_json_error("failed to delete file", 0);
        }
        const char* disp = make_relative_display(ctx->workspace_root, resolved);
        int         added = 0;
        int         removed = 0;
        char*       diff = generate_simple_diff(disp, orig_content, "", &added, &removed);
        free(orig_content);
        if (!dry_run && ctx->on_file_diff && diff && diff[0]) {
            ctx->on_file_diff(ctx->tool_call_id, disp, diff, ctx->callback_udata);
        }
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        if (dry_run) {
            csilk_json_add_bool(res, "dry_run", true);
        }
        csilk_json_add_string(res, "path", disp);
        csilk_json_add_bool(res, "deleted", true);
        csilk_json_add_number(res, "lines_added", (double)added);
        csilk_json_add_number(res, "lines_removed", (double)removed);
        csilk_json_add_string(res, "diff", diff ? diff : "");
        free(diff);
        if (!dry_run && verify_cmd && verify_cmd[0] &&
            !(ctx->cancel_token && *ctx->cancel_token)) {
            run_apply_patch_verify(ctx, verify_cmd, verify_timeout_ms, res);
        }
        return ai_tool_json_serialize_free(res);
    }

    const char* old_text = csilk_json_get_string(args, "old_text");
    const char* new_text = csilk_json_get_string(args, "new_text");
    bool        create_if_missing = (csilk_json_get_bool(args, "create_if_missing") != 0);
    bool        replace_all = (csilk_json_get_bool(args, "replace_all") != 0);

    bool   existed = (access(resolved, F_OK) == 0);
    size_t old_len = 0;
    char*  orig_content = existed ? read_entire_file(resolved, 8 * 1024 * 1024, &old_len) : strdup("");
    if (!orig_content) {
        return ai_tool_json_error("failed to read target file (missing or too large)", 0);
    }
    if (existed && ((patch && patch[0]) || (old_text && old_text[0])) &&
        buffer_looks_binary(orig_content, old_len)) {
        free(orig_content);
        return ai_tool_json_error("binary file cannot be patched as text", 0);
    }

    char*  updated = NULL;
    size_t updated_len = 0;
    if (patch && patch[0]) {
        if (!existed) {
            free(orig_content);
            return ai_tool_json_error("target file does not exist for unified diff patch", 0);
        }
        if (apply_unified_diff_hunks(
                orig_content, patch, &updated, &updated_len, err_buf, sizeof(err_buf)) != 0) {
            free(orig_content);
            return ai_tool_json_error(err_buf[0] ? err_buf : "patch failed", 0);
        }
    } else if (old_text && old_text[0]) {
        if (!existed) {
            free(orig_content);
            return ai_tool_json_error("target file does not exist", 0);
        }
        updated = replace_substring(
            orig_content, old_text, new_text ? new_text : "", replace_all, err_buf, sizeof(err_buf));
        if (!updated) {
            free(orig_content);
            return ai_tool_json_error(err_buf[0] ? err_buf : "replacement failed", 0);
        }
        updated_len = strlen(updated);
    } else if (new_text != NULL && (create_if_missing || !existed || old_len == 0)) {
        updated = strdup(new_text);
        updated_len = updated ? strlen(updated) : 0;
    } else {
        free(orig_content);
        return ai_tool_json_error(
            "provide (old_text + new_text), patch (unified diff or *** Begin Patch), delete=true, or (new_text + create_if_missing=true)",
            0);
    }

    if (!updated) {
        free(orig_content);
        return ai_tool_json_error("out of memory applying patch", 0);
    }

    if (!dry_run) {
        if (ensure_parent_dirs(resolved) != 0 ||
            write_file_atomic(resolved, updated, updated_len) != 0) {
            free(orig_content);
            free(updated);
            return ai_tool_json_error("failed to write file atomically", 0);
        }
    }

    const char* disp = make_relative_display(ctx->workspace_root, resolved);
    int         added = 0;
    int         removed = 0;
    char*       diff = generate_simple_diff(disp, orig_content, updated, &added, &removed);
    free(orig_content);
    free(updated);

    if (!dry_run && ctx->on_file_diff && diff && diff[0]) {
        ctx->on_file_diff(ctx->tool_call_id, disp, diff, ctx->callback_udata);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    if (dry_run) {
        csilk_json_add_bool(res, "dry_run", true);
    }
    csilk_json_add_string(res, "path", disp);
    csilk_json_add_bool(res, "created", !existed);
    csilk_json_add_number(res, "lines_added", (double)added);
    csilk_json_add_number(res, "lines_removed", (double)removed);
    csilk_json_add_string(res, "diff", diff ? diff : "");
    free(diff);
    if (!dry_run && verify_cmd && verify_cmd[0] &&
        !(ctx->cancel_token && *ctx->cancel_token)) {
        run_apply_patch_verify(ctx, verify_cmd, verify_timeout_ms, res);
    }
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 5: shell_exec                                                         */
/* -------------------------------------------------------------------------- */

typedef struct {
    const ai_tool_context_t* ctx;
} shell_chunk_bridge_t;

static void
shell_chunk_forward(const char* stream, const char* chunk, void* udata)
{
    shell_chunk_bridge_t* b = (shell_chunk_bridge_t*)udata;
    if (b && b->ctx && b->ctx->on_output_chunk) {
        b->ctx->on_output_chunk(b->ctx->tool_call_id, stream, chunk, b->ctx->callback_udata);
    }
}

static char*
exec_shell_exec(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* command = csilk_json_get_string(args, "command");
    const char* cwd = csilk_json_get_string(args, "cwd");
    if (!cwd || !cwd[0]) {
        cwd = csilk_json_get_string(args, "workdir");
    }
    int         timeout_ms = (int)db_get_int(args, "timeout_ms");
    const csilk_json_t* an_node = csilk_json_get(args, "allow_network");
    bool        allow_net = an_node ? csilk_json_as_bool(an_node, false)
                                    : coding_sandbox_get_default_network_access();
    if (!command || !command[0]) {
        return ai_tool_json_error("command is required", 0);
    }

    shell_chunk_bridge_t bridge = {.ctx = ctx};
    coding_shell_result_t sres;
    coding_shell_run_ex(ctx->workspace_root,
                        (const char* const*)ctx->extra_writable_dirs,
                        ctx->extra_writable_dir_count,
                        cwd,
                        command,
                        ctx->sandbox_mode,
                        allow_net,
                        timeout_ms,
                        ctx->cancel_token,
                        ctx->on_output_chunk ? shell_chunk_forward : NULL,
                        &bridge,
                        &sres);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_number(res, "exit_code", (double)sres.exit_code);
    csilk_json_add_bool(res, "timed_out", sres.timed_out);
    csilk_json_add_bool(res, "cancelled", sres.cancelled);
    csilk_json_add_bool(res, "truncated", sres.truncated);
    csilk_json_add_string(res, "sandbox_backend", sres.sandbox_backend);
    if (sres.log_path[0]) {
        csilk_json_add_string(res, "log_path", sres.log_path);
    }
    csilk_json_add_string(res, "stdout", sres.stdout_buf ? sres.stdout_buf : "");
    csilk_json_add_string(res, "stderr", sres.stderr_buf ? sres.stderr_buf : "");
    coding_shell_result_free(&sres);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 5b: run_checks                                                        */
/* -------------------------------------------------------------------------- */

#define RUN_CHECKS_MAX_CMDS 12
#define RUN_CHECKS_DEFAULT_TIMEOUT_MS 60000
#define RUN_CHECKS_MAX_TIMEOUT_MS 180000

typedef struct {
    char                  name[128];
    const char*           command;
    const char*           cwd;
    int                   timeout_ms;
    bool                  executed;
    bool                  skipped;
    bool                  passed;
    bool                  timed_out;
    bool                  cancelled;
    int                   exit_code;
    int64_t               duration_ms;
    coding_shell_result_t sres;
} run_check_item_t;

typedef struct {
    const ai_tool_context_t* ctx;
    bool                     allow_net;
    run_check_item_t*        items;
    size_t                   count;
    size_t                   next_idx;
    pthread_mutex_t          lock;
} run_check_pool_t;

static int64_t
rc_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

static void*
run_check_worker(void* arg)
{
    run_check_pool_t* p = (run_check_pool_t*)arg;
    for (;;) {
        pthread_mutex_lock(&p->lock);
        if (p->next_idx >= p->count) {
            pthread_mutex_unlock(&p->lock);
            break;
        }
        size_t idx = p->next_idx++;
        pthread_mutex_unlock(&p->lock);

        run_check_item_t* it = &p->items[idx];
        if (p->ctx->cancel_token && *p->ctx->cancel_token) {
            it->skipped = true;
            it->cancelled = true;
            it->exit_code = -1;
            continue;
        }

        int64_t t0 = rc_now_ms();
        coding_shell_run_ex(p->ctx->workspace_root,
                            (const char* const*)p->ctx->extra_writable_dirs,
                            p->ctx->extra_writable_dir_count,
                            it->cwd,
                            it->command,
                            p->ctx->sandbox_mode,
                            p->allow_net,
                            it->timeout_ms,
                            p->ctx->cancel_token,
                            NULL,
                            NULL,
                            &it->sres);
        it->duration_ms = rc_now_ms() - t0;
        it->executed = true;
        it->exit_code = it->sres.exit_code;
        it->timed_out = it->sres.timed_out;
        it->cancelled = it->sres.cancelled;
        it->passed = (!it->timed_out && !it->cancelled && it->exit_code == 0);
    }
    return NULL;
}

static char*
exec_run_checks(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const csilk_json_t* cmds = csilk_json_get_array(args, "commands");
    if (!cmds || !csilk_json_is_array(cmds) || csilk_json_array_size(cmds) == 0) {
        return ai_tool_json_error("commands must be a non-empty array (1..12 items)", 0);
    }
    size_t n = csilk_json_array_size(cmds);
    if (n > RUN_CHECKS_MAX_CMDS) {
        n = RUN_CHECKS_MAX_CMDS;
    }

    int concurrency = (int)db_get_int(args, "concurrency");
    if (concurrency <= 0) {
        concurrency = 4;
    }
    if (concurrency > 8) {
        concurrency = 8;
    }
    int default_timeout = (int)db_get_int(args, "timeout_ms");
    if (default_timeout <= 0) {
        default_timeout = RUN_CHECKS_DEFAULT_TIMEOUT_MS;
    }
    if (default_timeout > RUN_CHECKS_MAX_TIMEOUT_MS) {
        default_timeout = RUN_CHECKS_MAX_TIMEOUT_MS;
    }
    const char* out_mode_raw = csilk_json_get_string(args, "output_mode");
    bool        compact = true;
    const char* out_mode_label = "compact";
    if (out_mode_raw && strcasecmp(out_mode_raw, "full") == 0) {
        compact = false;
        out_mode_label = "full";
    }
    const csilk_json_t* an_node = csilk_json_get(args, "allow_network");
    bool allow_net = an_node ? csilk_json_as_bool(an_node, false)
                             : coding_sandbox_get_default_network_access();

    run_check_item_t items[RUN_CHECKS_MAX_CMDS];
    memset(items, 0, sizeof(items));
    size_t valid_n = 0;
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* entry = csilk_json_array_get(cmds, i);
        if (!entry || !csilk_json_is_object(entry)) {
            continue;
        }
        const char* cmd = csilk_json_get_string(entry, "command");
        if (!cmd || !cmd[0]) {
            continue;
        }
        run_check_item_t* it = &items[valid_n];
        const char*       nm = csilk_json_get_string(entry, "name");
        if (nm && nm[0]) {
            snprintf(it->name, sizeof(it->name), "%s", nm);
        } else {
            snprintf(it->name, sizeof(it->name), "check_%zu", valid_n + 1);
        }
        it->command = cmd;
        const char* cwd = csilk_json_get_string(entry, "cwd");
        it->cwd = (cwd && cwd[0]) ? cwd : NULL;
        int tmo = (int)db_get_int(entry, "timeout_ms");
        if (tmo <= 0) {
            tmo = default_timeout;
        }
        if (tmo > RUN_CHECKS_MAX_TIMEOUT_MS) {
            tmo = RUN_CHECKS_MAX_TIMEOUT_MS;
        }
        it->timeout_ms = tmo;
        it->exit_code = -1;
        valid_n++;
    }
    if (valid_n == 0) {
        return ai_tool_json_error("no valid commands found in commands array", 0);
    }

    int64_t          t_all_start = rc_now_ms();
    run_check_pool_t pool = {
        .ctx = ctx,
        .allow_net = allow_net,
        .items = items,
        .count = valid_n,
        .next_idx = 0,
        .lock = PTHREAD_MUTEX_INITIALIZER,
    };

    size_t    worker_n = (size_t)concurrency < valid_n ? (size_t)concurrency : valid_n;
    pthread_t threads[8];
    bool      started[8] = {false};
    if (worker_n <= 1) {
        run_check_worker(&pool);
    } else {
        for (size_t w = 0; w < worker_n; w++) {
            if (pthread_create(&threads[w], NULL, run_check_worker, &pool) == 0) {
                started[w] = true;
            }
        }
        bool any_started = false;
        for (size_t w = 0; w < worker_n; w++) {
            if (started[w]) {
                any_started = true;
                pthread_join(threads[w], NULL);
            }
        }
        if (!any_started) {
            run_check_worker(&pool);
        }
    }
    pthread_mutex_destroy(&pool.lock);
    int64_t total_ms = rc_now_ms() - t_all_start;

    int           passed = 0;
    int           failed = 0;
    int           skipped = 0;
    bool          any_cancelled = false;
    csilk_json_t* results = csilk_json_array();

    for (size_t i = 0; i < valid_n; i++) {
        run_check_item_t* it = &items[i];
        if (it->cancelled) {
            any_cancelled = true;
        }
        if (it->skipped) {
            skipped++;
        } else if (it->passed) {
            passed++;
        } else {
            failed++;
        }

        char summary[256];
        if (it->skipped) {
            snprintf(summary, sizeof(summary), "SKIP %.120s (cancelled)", it->name);
        } else if (it->cancelled) {
            snprintf(summary, sizeof(summary), "CANCEL %.120s (%lldms)", it->name, (long long)it->duration_ms);
        } else if (it->timed_out) {
            snprintf(summary, sizeof(summary), "TIMEOUT %.120s (%lldms)", it->name, (long long)it->duration_ms);
        } else if (it->passed) {
            snprintf(summary, sizeof(summary), "PASS %.120s (%lldms)", it->name, (long long)it->duration_ms);
        } else {
            snprintf(summary,
                     sizeof(summary),
                     "FAIL %.120s (exit %d, %lldms)",
                     it->name,
                     it->exit_code,
                     (long long)it->duration_ms);
        }

        csilk_json_t* ro = csilk_json_object();
        csilk_json_add_string(ro, "name", it->name);
        csilk_json_add_string(ro, "command", it->command);
        csilk_json_add_number(ro, "exit_code", (double)it->exit_code);
        csilk_json_add_bool(ro, "passed", it->passed);
        csilk_json_add_bool(ro, "timed_out", it->timed_out);
        csilk_json_add_bool(ro, "cancelled", it->cancelled);
        csilk_json_add_bool(ro, "skipped", it->skipped);
        csilk_json_add_number(ro, "duration_ms", (double)it->duration_ms);
        csilk_json_add_string(ro, "summary", summary);
        if (it->sres.log_path[0]) {
            csilk_json_add_string(ro, "log_path", it->sres.log_path);
        }
        bool include_output = !it->skipped && (!compact || !it->passed || it->timed_out || it->cancelled);
        if (include_output) {
            csilk_json_add_string(ro, "stdout", it->sres.stdout_buf ? it->sres.stdout_buf : "");
            csilk_json_add_string(ro, "stderr", it->sres.stderr_buf ? it->sres.stderr_buf : "");
        }
        csilk_json_array_append(results, ro);
        if (it->executed) {
            coding_shell_result_free(&it->sres);
        }
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", (failed == 0 && !any_cancelled));
    csilk_json_add_number(res, "passed", (double)passed);
    csilk_json_add_number(res, "failed", (double)failed);
    csilk_json_add_number(res, "skipped", (double)skipped);
    csilk_json_add_bool(res, "cancelled", any_cancelled);
    csilk_json_add_number(res, "duration_ms", (double)total_ms);
    csilk_json_add_string(res, "output_mode", out_mode_label);
    csilk_json_add_array(res, "results", results);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 6: find_files                                                         */
/* -------------------------------------------------------------------------- */

static bool
has_glob_meta(const char* s)
{
    return s && strpbrk(s, "*?[") != NULL;
}

static void
find_files_walk(const char*   root_real,
                const char*   dir_path,
                const char*   pattern,
                bool          is_glob,
                int           depth,
                int           max_results,
                int*          found,
                bool*         truncated,
                csilk_json_t* files)
{
    if (depth > 12 || *found >= max_results) {
        return;
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (should_skip_dir(ent->d_name) || strcmp(ent->d_name, ".cache") == 0 ||
            strcmp(ent->d_name, "dist") == 0) {
            continue;
        }
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name) >= (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (lstat(full, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            find_files_walk(
                root_real, full, pattern, is_glob, depth + 1, max_results, found, truncated, files);
            continue;
        }
        if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
            continue;
        }
        const char* rel = make_relative_display(root_real, full);
        bool        match = false;
        if (!pattern || !pattern[0] || strcmp(pattern, "*") == 0) {
            match = true;
        } else if (is_glob) {
            match = (fnmatch(pattern, rel, FNM_CASEFOLD) == 0) ||
                    (fnmatch(pattern, ent->d_name, FNM_CASEFOLD) == 0);
        } else {
            match = (strcasestr(rel, pattern) != NULL);
        }
        if (match) {
            if (*found >= max_results) {
                *truncated = true;
                break;
            }
            csilk_json_array_append(files, csilk_json_string_new(rel));
            (*found)++;
        }
    }
    closedir(d);
}

typedef struct {
    char    rel[PATH_MAX];
    int64_t mtime_sec;
    int64_t mtime_nsec;
} find_entry_t;

static int
find_entry_mtime_cmp(const void* a, const void* b)
{
    const find_entry_t* ea = (const find_entry_t*)a;
    const find_entry_t* eb = (const find_entry_t*)b;
    if (ea->mtime_sec != eb->mtime_sec) {
        return (eb->mtime_sec > ea->mtime_sec) ? 1 : -1;
    }
    if (ea->mtime_nsec != eb->mtime_nsec) {
        return (eb->mtime_nsec > ea->mtime_nsec) ? 1 : -1;
    }
    return strcmp(ea->rel, eb->rel);
}

static void
collect_find_entry(find_entry_t** arr,
                   size_t*        count,
                   size_t*        cap,
                   const char*    abs_path,
                   const char*    rel_path)
{
    if (*count >= *cap) {
        size_t        ncap = (*cap == 0) ? 128 : (*cap * 2);
        find_entry_t* na = (find_entry_t*)realloc(*arr, ncap * sizeof(find_entry_t));
        if (!na) {
            return;
        }
        *arr = na;
        *cap = ncap;
    }
    find_entry_t* e = &(*arr)[(*count)++];
    snprintf(e->rel, sizeof(e->rel), "%s", rel_path);
    struct stat fst;
    if (stat(abs_path, &fst) == 0) {
        e->mtime_sec = (int64_t)fst.st_mtim.tv_sec;
        e->mtime_nsec = (int64_t)fst.st_mtim.tv_nsec;
    } else {
        e->mtime_sec = 0;
        e->mtime_nsec = 0;
    }
}

static char*
exec_find_files(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* pattern = csilk_json_get_string(args, "pattern");
    const char* rel_path = csilk_json_get_string(args, "path");
    const char* sort_by_raw = csilk_json_get_string(args, "sort_by");
    bool        sort_mtime = (sort_by_raw && strcasecmp(sort_by_raw, "mtime") == 0);
    const char* sort_by_label = sort_mtime ? "mtime" : "path";
    bool        include_hidden = csilk_json_as_bool(csilk_json_get(args, "include_hidden"), false);
    int         max_results = (int)db_get_int(args, "max_results");
    if (!pattern || !pattern[0]) {
        pattern = "*";
    }
    if (max_results <= 0) {
        max_results = 100;
    }
    if (max_results > 500) {
        max_results = 500;
    }
    int collect_cap = sort_mtime ? (max_results * 4) : max_results;
    if (collect_cap > 2000) {
        collect_cap = 2000;
    }

    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               (rel_path && rel_path[0]) ? rel_path : ".",
                               false,
                               allow_outside,
                               false,
                               resolved,
                               sizeof(resolved),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid path", 0);
    }

    struct stat st;
    if (stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return ai_tool_json_error("path is not a directory", 0);
    }

    csilk_json_t* files = csilk_json_array();
    int           found = 0;
    bool          truncated = false;
    bool          is_glob = has_glob_meta(pattern);
    bool          used_rg = false;
    find_entry_t* mentries = NULL;
    size_t        mcount = 0;
    size_t        mcap = 0;

    int out_pipe[2] = {-1, -1};
    if (pipe(out_pipe) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            close(out_pipe[0]);
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) {
                    close(devnull);
                }
            }
            dup2(out_pipe[1], STDOUT_FILENO);
            close(out_pipe[1]);
            const char* argv[24];
            int         idx = 0;
            argv[idx++] = "rg";
            argv[idx++] = "--files";
            argv[idx++] = "--color";
            argv[idx++] = "never";
            if (include_hidden) {
                argv[idx++] = "--hidden";
            }
            argv[idx++] = "--glob";
            argv[idx++] = "!.git";
            argv[idx++] = "--glob";
            argv[idx++] = "!node_modules";
            if (is_glob && pattern && pattern[0] && strcmp(pattern, "*") != 0) {
                argv[idx++] = "--iglob";
                argv[idx++] = pattern;
            }
            argv[idx++] = "--";
            argv[idx++] = resolved;
            argv[idx] = NULL;
            execvp("rg", (char* const*)argv);
            _exit(127);
        }
        close(out_pipe[1]);
        if (pid > 0) {
            FILE* fp = fdopen(out_pipe[0], "r");
            if (fp) {
                char*   line = NULL;
                size_t  cap = 0;
                ssize_t len = 0;
                while ((len = getline(&line, &cap, fp)) >= 0) {
                    if (len > 0 && line[len - 1] == '\n') {
                        line[len - 1] = '\0';
                    }
                    if (!line[0]) {
                        continue;
                    }
                    const char* rel = make_relative_display(ctx->workspace_root, line);
                    bool        match = true;
                    if (!is_glob && pattern && pattern[0] && strcmp(pattern, "*") != 0) {
                        match = (strcasestr(rel, pattern) != NULL);
                    }
                    if (match) {
                        if (found >= collect_cap) {
                            truncated = true;
                            break;
                        }
                        if (sort_mtime) {
                            collect_find_entry(&mentries, &mcount, &mcap, line, rel);
                        } else {
                            csilk_json_array_append(files, csilk_json_string_new(rel));
                        }
                        found++;
                    }
                }
                free(line);
                fclose(fp);
            } else {
                close(out_pipe[0]);
            }
            int status = 0;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            if (WIFEXITED(status) && (WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 1)) {
                used_rg = true;
            }
        } else {
            close(out_pipe[0]);
        }
    }

    if (!used_rg) {
        free(mentries);
        mentries = NULL;
        mcount = 0;
        mcap = 0;
        csilk_json_free(files);
        files = csilk_json_array();
        found = 0;
        truncated = false;
        find_files_walk(ctx->workspace_root,
                        resolved,
                        pattern,
                        is_glob,
                        1,
                        max_results,
                        &found,
                        &truncated,
                        files);
    } else if (sort_mtime && mcount > 0) {
        qsort(mentries, mcount, sizeof(find_entry_t), find_entry_mtime_cmp);
        size_t emit = mcount < (size_t)max_results ? mcount : (size_t)max_results;
        if (mcount > (size_t)max_results) {
            truncated = true;
        }
        for (size_t i = 0; i < emit; i++) {
            csilk_json_array_append(files, csilk_json_string_new(mentries[i].rel));
        }
    }
    free(mentries);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "pattern", pattern);
    csilk_json_add_string(res, "sort_by", sort_by_label);
    csilk_json_add_array(res, "files", files);
    csilk_json_add_bool(res, "truncated", truncated);
    csilk_json_add_bool(res, "gitignore_aware", used_rg);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 7: update_plan                                                        */
/* -------------------------------------------------------------------------- */

static bool
is_valid_plan_status(const char* s)
{
    return s && (strcmp(s, "pending") == 0 || strcmp(s, "in_progress") == 0 ||
                 strcmp(s, "completed") == 0);
}

static char*
exec_update_plan(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const csilk_json_t* plan_arr = csilk_json_get_array(args, "plan");
    if (!plan_arr || !csilk_json_is_array(plan_arr)) {
        return ai_tool_json_error("plan must be an array of {step, status}", 0);
    }
    const char*   explanation = csilk_json_get_string(args, "explanation");
    size_t        n = csilk_json_array_size(plan_arr);
    int           completed = 0;
    int           in_progress = 0;
    int           pending = 0;
    csilk_json_t* norm_plan = csilk_json_array();

    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* item = csilk_json_array_get(plan_arr, i);
        if (!item || !csilk_json_is_object(item)) {
            csilk_json_free(norm_plan);
            return ai_tool_json_error("each plan item must be an object with step and status", 0);
        }
        const char* step = csilk_json_get_string(item, "step");
        const char* status = csilk_json_get_string(item, "status");
        if (!step || !step[0]) {
            csilk_json_free(norm_plan);
            return ai_tool_json_error("plan item step must be a non-empty string", 0);
        }
        if (!is_valid_plan_status(status)) {
            csilk_json_free(norm_plan);
            return ai_tool_json_error(
                "plan item status must be pending, in_progress, or completed", 0);
        }
        if (strcmp(status, "completed") == 0) {
            completed++;
        } else if (strcmp(status, "in_progress") == 0) {
            in_progress++;
        } else {
            pending++;
        }
        csilk_json_t* ni = csilk_json_object();
        csilk_json_add_string(ni, "step", step);
        csilk_json_add_string(ni, "status", status);
        csilk_json_array_append(norm_plan, ni);
    }

    csilk_json_t* payload = csilk_json_object();
    if (explanation && explanation[0]) {
        csilk_json_add_string(payload, "explanation", explanation);
    }
    csilk_json_add_array(payload, "plan", norm_plan);
    size_t plen = 0;
    char*  pjson = csilk_json_serialize(payload, &plen);
    csilk_json_free(payload);

    if (ctx && ctx->on_plan_update && pjson) {
        pthread_mutex_lock(&s_plan_cb_lock);
        ctx->on_plan_update(ctx->tool_call_id, pjson, ctx->callback_udata);
        pthread_mutex_unlock(&s_plan_cb_lock);
    }
    free(pjson);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_number(res, "steps", (double)n);
    csilk_json_add_number(res, "completed", (double)completed);
    csilk_json_add_number(res, "in_progress", (double)in_progress);
    csilk_json_add_number(res, "pending", (double)pending);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 8-10: shell_start / shell_poll / shell_stop                           */
/* -------------------------------------------------------------------------- */

static char*
exec_shell_start(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* command = csilk_json_get_string(args, "command");
    const char* cwd = csilk_json_get_string(args, "cwd");
    if (!cwd || !cwd[0]) {
        cwd = csilk_json_get_string(args, "workdir");
    }
    const csilk_json_t* an_node = csilk_json_get(args, "allow_network");
    bool        allow_net = an_node ? csilk_json_as_bool(an_node, false)
                                    : coding_sandbox_get_default_network_access();
    bool        use_pty = (csilk_json_get_bool(args, "tty") != 0);
    int         cols = (int)db_get_int(args, "cols");
    int         rows = (int)db_get_int(args, "rows");
    int         wait_ms = (int)db_get_int(args, "wait_ms");
    if (wait_ms <= 0) {
        wait_ms = (int)db_get_int(args, "yield_time_ms");
    }
    if (!command || !command[0]) {
        return ai_tool_json_error("command is required", 0);
    }
    char  proc_id[32] = {0};
    char* initial_out = NULL;
    bool  running = false;
    int   exit_code = -1;
    char  err_buf[256] = {0};
    if (coding_bg_proc_start_pty(ctx->workspace_root,
                                 (const char* const*)ctx->extra_writable_dirs,
                                 ctx->extra_writable_dir_count,
                                 cwd,
                                 command,
                                 ctx->sandbox_mode,
                                 allow_net,
                                 use_pty,
                                 cols > 0 ? cols : 120,
                                 rows > 0 ? rows : 24,
                                 wait_ms > 0 ? wait_ms : 500,
                                 proc_id,
                                 sizeof(proc_id),
                                 &initial_out,
                                 &running,
                                 &exit_code,
                                 err_buf,
                                 sizeof(err_buf)) != 0) {
        free(initial_out);
        return ai_tool_json_error(err_buf[0] ? err_buf : "failed to start background process", 0);
    }
    const char* sb_backend = "direct";
    const char* forced_sb = getenv("PICO_AGENT_SANDBOX_BACKEND");
    if (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS) {
        sb_backend = "danger-full-access";
    } else if (forced_sb && strcasecmp(forced_sb, "landlock") == 0) {
        sb_backend = coding_landlock_available() ? "landlock" : "direct";
    } else if (forced_sb && strcasecmp(forced_sb, "direct") == 0) {
        sb_backend = "direct";
    } else if (coding_bwrap_available()) {
        sb_backend = "bwrap";
    } else if (coding_landlock_available()) {
        sb_backend = "landlock";
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "proc_id", proc_id);
    csilk_json_add_bool(res, "running", running);
    csilk_json_add_bool(res, "tty", use_pty);
    csilk_json_add_string(res, "sandbox_backend", sb_backend);
    csilk_json_add_number(res, "exit_code", (double)exit_code);
    csilk_json_add_string(res, "output", initial_out ? initial_out : "");
    free(initial_out);
    return ai_tool_json_serialize_free(res);
}

static char*
exec_shell_poll(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* proc_id = csilk_json_get_string(args, "proc_id");
    const char* stdin_data = csilk_json_get_string(args, "stdin_data");
    if (!stdin_data) {
        stdin_data = csilk_json_get_string(args, "chars");
    }
    int         wait_ms = (int)db_get_int(args, "wait_ms");
    if (wait_ms <= 0) {
        wait_ms = (int)db_get_int(args, "yield_time_ms");
    }
    if (!proc_id || !proc_id[0]) {
        return ai_tool_json_error("proc_id is required", 0);
    }
    char* chunk = NULL;
    bool  running = false;
    int   exit_code = -1;
    char  err_buf[256] = {0};
    if (coding_bg_proc_poll_cancel(proc_id,
                                   stdin_data,
                                   wait_ms > 0 ? wait_ms : 500,
                                   ctx ? ctx->cancel_token : NULL,
                                   &chunk,
                                   &running,
                                   &exit_code,
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
        free(chunk);
        return ai_tool_json_error(err_buf[0] ? err_buf : "poll failed", 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "proc_id", proc_id);
    csilk_json_add_bool(res, "running", running);
    csilk_json_add_number(res, "exit_code", (double)exit_code);
    csilk_json_add_string(res, "output", chunk ? chunk : "");
    free(chunk);
    return ai_tool_json_serialize_free(res);
}

static char*
exec_shell_stop(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    (void)ctx;
    const char* proc_id = csilk_json_get_string(args, "proc_id");
    const char* sig_name = csilk_json_get_string(args, "signal");
    int         sig = SIGTERM;
    if (sig_name && sig_name[0]) {
        if (strcasecmp(sig_name, "INT") == 0 || strcasecmp(sig_name, "SIGINT") == 0) {
            sig = SIGINT;
        } else if (strcasecmp(sig_name, "KILL") == 0 || strcasecmp(sig_name, "SIGKILL") == 0) {
            sig = SIGKILL;
        }
    }
    if (!proc_id || !proc_id[0]) {
        return ai_tool_json_error("proc_id is required", 0);
    }
    int  exit_code = -1;
    char err_buf[256] = {0};
    if (coding_bg_proc_stop_signal(proc_id, sig, &exit_code, err_buf, sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "stop failed", 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "proc_id", proc_id);
    csilk_json_add_bool(res, "stopped", true);
    csilk_json_add_number(res, "exit_code", (double)exit_code);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 11: view_image                                                        */
/* -------------------------------------------------------------------------- */

static char*
exec_view_image(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* rel_path = csilk_json_get_string(args, "path");
    const char* prompt = csilk_json_get_string(args, "prompt");
    if (!rel_path || !rel_path[0]) {
        return ai_tool_json_error("path is required", 0);
    }
    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               rel_path,
                               false,
                               allow_outside,
                               false,
                               resolved,
                               sizeof(resolved),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid image path", 0);
    }
    const char* paths[1] = {resolved};
    char*       analysis = NULL;
    if (coding_image_analyze_files(paths,
                                   1,
                                   prompt,
                                   ctx->provider_id,
                                   ctx->model_name,
                                   &analysis,
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
        free(analysis);
        return ai_tool_json_error(err_buf[0] ? err_buf : "image analysis failed", 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "path", make_relative_display(ctx->workspace_root, resolved));
    csilk_json_add_string(res, "analysis", analysis ? analysis : "");
    free(analysis);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 12: delegate_task & async multi-agent subagent toolset                */
/* -------------------------------------------------------------------------- */

static csilk_json_t*
subagent_info_to_json(const coding_subagent_info_t* info, const char* summary)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "agent_id", info->agent_id);
    csilk_json_add_string(o, "role", info->role);
    csilk_json_add_string(o, "status", coding_subagent_status_to_string(info->status));
    csilk_json_add_string(o, "mode", ai_sandbox_mode_to_string(info->sandbox_mode));
    csilk_json_add_string(o, "task", info->task_preview);
    if (info->model_name[0]) {
        csilk_json_add_string(o, "model", info->model_name);
    }
    if (info->current_tool[0]) {
        csilk_json_add_string(o, "current_tool", info->current_tool);
    }
    csilk_json_add_number(o, "depth", (double)info->depth);
    csilk_json_add_number(o, "turns_completed", (double)info->turns_completed);
    csilk_json_add_number(o, "iterations", (double)info->iterations_done);
    csilk_json_add_number(o, "tool_calls", (double)info->tool_calls_count);
    csilk_json_add_number(o, "prompt_tokens", (double)info->prompt_tokens);
    csilk_json_add_number(o, "completion_tokens", (double)info->completion_tokens);
    csilk_json_add_number(o, "total_tokens", (double)info->total_tokens);
    csilk_json_add_number(o, "cost_usd", info->total_cost);
    if (info->downgraded) {
        csilk_json_add_bool(o, "downgraded", true);
    }
    if (info->worktree_path[0]) {
        csilk_json_add_string(o, "worktree_path", info->worktree_path);
    }
    if (info->worktree_diff_stat[0]) {
        csilk_json_add_string(o, "worktree_diff_stat", info->worktree_diff_stat);
    }
    csilk_json_add_bool(o, "auto_routed_role", info->auto_routed_role);
    if (info->error[0]) {
        csilk_json_add_string(o, "error", info->error);
    }
    if (summary) {
        csilk_json_add_string(o, "summary", summary);
    }
    return o;
}

static char*
exec_subagent_spawn_common(const ai_tool_context_t* ctx,
                           const csilk_json_t*      args,
                           bool                     default_background)
{
    const char* task = csilk_json_get_string(args, "task");
    if (!task || !task[0]) {
        return ai_tool_json_error("task is required", 0);
    }
    bool background = default_background;
    const csilk_json_t* bg_n = csilk_json_get(args, "background");
    if (bg_n && csilk_json_is_bool(bg_n)) {
        background = csilk_json_bool_value(bg_n);
    }
    bool fork_context = false;
    const csilk_json_t* fc_n = csilk_json_get(args, "fork_context");
    if (fc_n && csilk_json_is_bool(fc_n)) {
        fork_context = csilk_json_bool_value(fc_n);
    }
    int max_turns = (int)db_get_int(args, "max_turns");
    if (max_turns < 0) {
        max_turns = 0;
    }
    if (max_turns > 30) {
        max_turns = 30;
    }

    const char* isolation = csilk_json_get_string(args, "isolation");
    bool        use_worktree = (isolation && strcasecmp(isolation, "worktree") == 0);
    coding_subagent_spawn_opts_t sopts = {
        .user_id = (int)ctx->user_id,
        .task = task,
        .role = csilk_json_get_string(args, "role"),
        .mode = csilk_json_get_string(args, "mode"),
        .workspace_root = ctx->workspace_root,
        .cwd = csilk_json_get_string(args, "cwd"),
        .extra_writable_dirs = (const char* const*)ctx->extra_writable_dirs,
        .extra_writable_dir_count = ctx->extra_writable_dir_count,
        .parent_sandbox = ctx->sandbox_mode,
        .parent_approval = ctx->approval_policy,
        .parent_agent_id = ctx->subagent_id,
        .parent_depth = ctx->subagent_depth,
        .max_depth_override = ctx->subagent_max_depth,
        .max_turns = max_turns,
        .provider_id = ctx->provider_id,
        .model_name = csilk_json_get_string(args, "model"),
        .parent_model_name = ctx->model_name,
        .reasoning_effort = csilk_json_get_string(args, "reasoning_effort"),
        .tools_override = csilk_json_get_string(args, "tools"),
        .enable_web_search = ctx->enable_web_search,
        .background = background,
        .fork_context = fork_context,
        .use_worktree = use_worktree,
        .parent_messages = fork_context ? ctx->parent_messages : NULL,
        .sync_cancel_token = background ? NULL : ctx->cancel_token,
        .sync_tool_call_id = background ? NULL : ctx->tool_call_id,
        .sync_on_output_chunk = background ? NULL : ctx->on_output_chunk,
        .sync_on_file_diff = background ? NULL : ctx->on_file_diff,
        .sync_cb_udata = background ? NULL : ctx->callback_udata,
    };

    coding_subagent_info_t info;
    memset(&info, 0, sizeof(info));
    char* summary = NULL;
    char  err_buf[256] = {0};
    if (coding_subagent_spawn(&sopts, &info, background ? NULL : &summary, err_buf, sizeof(err_buf)) != 0) {
        free(summary);
        return ai_tool_json_error(err_buf[0] ? err_buf : "failed to spawn subagent", 0);
    }

    csilk_json_t* res = subagent_info_to_json(&info, summary ? summary : NULL);
    bool          ok = background || (info.status == CODING_SUBAGENT_COMPLETED);
    csilk_json_add_bool(res, "ok", ok);
    if (info.downgraded) {
        csilk_json_add_string(res,
                              "note",
                              "downgraded to read-only because parent session is not auto-approved workspace-write");
    }
    if (!ok && info.error[0] && !csilk_json_get(res, "error")) {
        csilk_json_add_string(res, "error", info.error);
    }
    free(summary);
    return ai_tool_json_serialize_free(res);
}

static char*
exec_delegate_task(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    return exec_subagent_spawn_common(ctx, args, false);
}

static char*
exec_spawn_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    return exec_subagent_spawn_common(ctx, args, true);
}

static char*
exec_send_to_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* agent_id = csilk_json_get_string(args, "agent_id");
    const char* message = csilk_json_get_string(args, "message");
    if (!agent_id || !agent_id[0] || !message || !message[0]) {
        return ai_tool_json_error("agent_id and message are required", 0);
    }
    bool wait = true;
    const csilk_json_t* w_n = csilk_json_get(args, "wait");
    if (w_n && csilk_json_is_bool(w_n)) {
        wait = csilk_json_bool_value(w_n);
    }
    int timeout_ms = (int)db_get_int(args, "timeout_ms");
    if (timeout_ms <= 0) {
        timeout_ms = 120000;
    }

    coding_subagent_info_t info;
    memset(&info, 0, sizeof(info));
    char* summary = NULL;
    bool  steered = false;
    char  err_buf[256] = {0};
    if (coding_subagent_send_cancel(agent_id,
                                    message,
                                    wait,
                                    timeout_ms,
                                    &info,
                                    wait ? &summary : NULL,
                                    &steered,
                                    ctx ? ctx->cancel_token : NULL,
                                    err_buf,
                                    sizeof(err_buf)) != 0) {
        free(summary);
        return ai_tool_json_error(err_buf[0] ? err_buf : "send_to_agent failed", 0);
    }
    csilk_json_t* res = subagent_info_to_json(&info, summary ? summary : NULL);
    bool          ok = (!wait) || steered || (info.status == CODING_SUBAGENT_COMPLETED);
    csilk_json_add_bool(res, "ok", ok);
    csilk_json_add_bool(res, "steered", steered);
    free(summary);
    return ai_tool_json_serialize_free(res);
}

static char*
exec_wait_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* id_ptrs[CODING_SUBAGENT_MAX_SLOTS];
    size_t      id_cnt = 0;

    const char* single_id = csilk_json_get_string(args, "agent_id");
    if (single_id && single_id[0]) {
        id_ptrs[id_cnt++] = single_id;
    }
    const csilk_json_t* arr = csilk_json_get_array(args, "agent_ids");
    if (arr && csilk_json_is_array(arr)) {
        size_t n = csilk_json_array_size(arr);
        for (size_t i = 0; i < n && id_cnt < CODING_SUBAGENT_MAX_SLOTS; i++) {
            const char* s = csilk_json_string_value(csilk_json_array_get(arr, i));
            if (s && s[0]) {
                id_ptrs[id_cnt++] = s;
            }
        }
    }

    bool wait_all = true;
    const csilk_json_t* wa_n = csilk_json_get(args, "wait_all");
    if (wa_n && csilk_json_is_bool(wa_n)) {
        wait_all = csilk_json_bool_value(wa_n);
    }
    int timeout_ms = (int)db_get_int(args, "timeout_ms");
    if (timeout_ms <= 0) {
        timeout_ms = 120000;
    }

    coding_subagent_info_t infos[CODING_SUBAGENT_MAX_SLOTS];
    char*                  summaries[CODING_SUBAGENT_MAX_SLOTS];
    memset(summaries, 0, sizeof(summaries));
    size_t out_cnt = 0;
    bool   timed_out = false;
    char   err_buf[256] = {0};

    if (coding_subagent_wait_cancel(id_cnt > 0 ? id_ptrs : NULL,
                                    id_cnt,
                                    wait_all,
                                    timeout_ms,
                                    infos,
                                    summaries,
                                    CODING_SUBAGENT_MAX_SLOTS,
                                    &out_cnt,
                                    &timed_out,
                                    ctx ? ctx->cancel_token : NULL,
                                    err_buf,
                                    sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "wait_agent failed", 0);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "timed_out", timed_out);
    csilk_json_t* agents = csilk_json_array();
    for (size_t i = 0; i < out_cnt; i++) {
        csilk_json_array_append(agents, subagent_info_to_json(&infos[i], summaries[i]));
        free(summaries[i]);
    }
    csilk_json_add_array(res, "agents", agents);
    return ai_tool_json_serialize_free(res);
}

static char*
exec_list_agents(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    bool include_defs = args ? (csilk_json_get_bool(args, "include_defs") != 0) : false;

    coding_subagent_info_t infos[CODING_SUBAGENT_MAX_SLOTS];
    size_t                 n = coding_subagent_list(infos, CODING_SUBAGENT_MAX_SLOTS);
    int                    max_c = 0, max_d = 0, def_t = 0;
    coding_subagent_get_limits(&max_c, &max_d, &def_t);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_t* agents = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        csilk_json_array_append(agents, subagent_info_to_json(&infos[i], NULL));
    }
    csilk_json_add_array(res, "agents", agents);

    const char* auto_mode_str =
        coding_subagent_auto_mode_to_string(coding_subagent_get_auto_mode());
    csilk_json_t* lim = csilk_json_object();
    csilk_json_add_number(lim, "max_concurrent", (double)max_c);
    csilk_json_add_number(lim, "max_depth", (double)max_d);
    csilk_json_add_number(lim, "default_max_turns", (double)def_t);
    csilk_json_add_string(lim, "auto_mode", auto_mode_str);
    csilk_json_add_object(res, "limits", lim);
    csilk_json_add_string(res, "auto_mode", auto_mode_str);

    if (include_defs) {
        coding_subagent_def_t defs[32];
        size_t                dn = coding_subagent_discover_defs(ctx->workspace_root, defs, 32);
        csilk_json_t*         darr = csilk_json_array();
        for (size_t i = 0; i < dn; i++) {
            csilk_json_t* d = csilk_json_object();
            csilk_json_add_string(d, "name", defs[i].name);
            csilk_json_add_string(d, "source", defs[i].source);
            csilk_json_add_string(d, "mode", ai_sandbox_mode_to_string(defs[i].mode));
            csilk_json_add_string(d, "description", defs[i].description);
            if (defs[i].when_to_use[0]) {
                csilk_json_add_string(d, "when_to_use", defs[i].when_to_use);
            }
            if (defs[i].triggers[0]) {
                csilk_json_add_string(d, "triggers", defs[i].triggers);
            }
            csilk_json_add_bool(d, "auto_invoke", defs[i].auto_invoke);
            if (defs[i].tools[0]) {
                csilk_json_add_string(d, "tools", defs[i].tools);
            }
            csilk_json_add_number(d, "max_turns", (double)defs[i].max_turns);
            csilk_json_array_append(darr, d);
        }
        csilk_json_add_array(res, "defs", darr);
    }
    return ai_tool_json_serialize_free(res);
}

static char*
exec_close_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    (void)ctx;
    const char* agent_id = csilk_json_get_string(args, "agent_id");
    if (!agent_id || !agent_id[0]) {
        return ai_tool_json_error("agent_id is required (id or 'all')", 0);
    }
    bool cancel_only = args ? (csilk_json_get_bool(args, "cancel_only") != 0) : false;
    char err_buf[256] = {0};
    int  rc = cancel_only ? coding_subagent_cancel(agent_id, err_buf, sizeof(err_buf))
                          : coding_subagent_close(agent_id, err_buf, sizeof(err_buf));
    if (rc != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "close_agent failed", 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "agent_id", agent_id);
    csilk_json_add_string(res, "action", cancel_only ? "cancelled" : "closed");
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 13: request_user_input                                                */
/* -------------------------------------------------------------------------- */

static char*
exec_request_user_input(const ai_tool_t*         tool,
                        const ai_tool_context_t* ctx,
                        const csilk_json_t*      args)
{
    (void)tool;
    const csilk_json_t* questions = args ? csilk_json_get_array(args, "questions") : NULL;
    if (!questions || !csilk_json_is_array(questions) || csilk_json_array_size(questions) == 0) {
        return ai_tool_json_error("questions array (1..3 items) is required", 0);
    }
    size_t n = csilk_json_array_size(questions);
    if (n > 3) {
        return ai_tool_json_error("at most 3 questions are allowed per request_user_input call", 0);
    }

    csilk_json_t* norm_q = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* q = csilk_json_array_get(questions, i);
        if (!q || !csilk_json_is_object(q)) {
            csilk_json_free(norm_q);
            return ai_tool_json_error("each question must be an object", 0);
        }
        const char* qtext = csilk_json_get_string(q, "question");
        if (!qtext || !qtext[0]) {
            csilk_json_free(norm_q);
            return ai_tool_json_error("each question requires a non-empty 'question' field", 0);
        }
        const char* qid = csilk_json_get_string(q, "id");
        char        auto_id[16];
        if (!qid || !qid[0]) {
            snprintf(auto_id, sizeof(auto_id), "q%zu", i + 1);
            qid = auto_id;
        }
        const char* header = csilk_json_get_string(q, "header");
        csilk_json_t* nq = csilk_json_object();
        csilk_json_add_string(nq, "id", qid);
        csilk_json_add_string(nq, "header", (header && header[0]) ? header : qid);
        csilk_json_add_string(nq, "question", qtext);
        const csilk_json_t* opts = csilk_json_get_array(q, "options");
        if (opts && csilk_json_is_array(opts)) {
            csilk_json_t* nopts = csilk_json_array();
            size_t on = csilk_json_array_size(opts);
            for (size_t oi = 0; oi < on && oi < 6; oi++) {
                const csilk_json_t* o = csilk_json_array_get(opts, oi);
                if (!o || !csilk_json_is_object(o)) {
                    continue;
                }
                const char* label = csilk_json_get_string(o, "label");
                if (!label || !label[0]) {
                    continue;
                }
                const char* desc = csilk_json_get_string(o, "description");
                csilk_json_t* no = csilk_json_object();
                csilk_json_add_string(no, "label", label);
                csilk_json_add_string(no, "description", desc ? desc : "");
                csilk_json_array_append(nopts, no);
            }
            csilk_json_add_array(nq, "options", nopts);
        }
        csilk_json_array_append(norm_q, nq);
    }

    if (!ctx || ctx->subagent_depth > 0 || !ctx->on_user_input_request) {
        csilk_json_free(norm_q);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", false);
        csilk_json_add_bool(res, "non_interactive", true);
        csilk_json_add_string(
            res,
            "error",
            "request_user_input is unavailable in non-interactive mode; proceed with a sensible default");
        return ai_tool_json_serialize_free(res);
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_array(payload, "questions", norm_q);
    size_t qlen = 0;
    char*  qjson = csilk_json_serialize(payload, &qlen);
    csilk_json_free(payload);
    if (!qjson) {
        return ai_tool_json_error("out of memory serializing questions", 0);
    }

    char ans_buf[4096] = {0};
    int  rc = ctx->on_user_input_request(
        ctx->tool_call_id, qjson, ans_buf, sizeof(ans_buf), ctx->callback_udata);
    free(qjson);

    if (rc != 0) {
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", false);
        csilk_json_add_bool(res, "cancelled", true);
        csilk_json_add_string(res, "error", "user cancelled input");
        return ai_tool_json_serialize_free(res);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_t* parsed = csilk_json_parse(ans_buf);
    if (parsed) {
        csilk_json_add_object(res, "answers", parsed);
    } else {
        csilk_json_add_string(res, "answers", ans_buf);
    }
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 14-15: list_mcp_resources / read_mcp_resource                         */
/* -------------------------------------------------------------------------- */

static char*
exec_list_mcp_resources(const ai_tool_t*         tool,
                        const ai_tool_context_t* ctx,
                        const csilk_json_t*      args)
{
    (void)tool;
    const char* server = args ? csilk_json_get_string(args, "server") : NULL;
    char        err_buf[256] = {0};
    char*       res = coding_local_mcp_list_resources(
        ctx ? ctx->workspace_root : NULL, server, err_buf, sizeof(err_buf));
    if (!res) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "failed to list MCP resources", 0);
    }
    return res;
}

static char*
exec_read_mcp_resource(const ai_tool_t*         tool,
                       const ai_tool_context_t* ctx,
                       const csilk_json_t*      args)
{
    (void)tool;
    const char* server = args ? csilk_json_get_string(args, "server") : NULL;
    const char* uri = args ? csilk_json_get_string(args, "uri") : NULL;
    if (!server || !server[0] || !uri || !uri[0]) {
        return ai_tool_json_error("server and uri are required", 0);
    }
    char  err_buf[256] = {0};
    char* res = coding_local_mcp_read_resource(
        ctx ? ctx->workspace_root : NULL, server, uri, err_buf, sizeof(err_buf));
    if (!res) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "failed to read MCP resource", 0);
    }
    return res;
}

static char*
exec_file_outline(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const csilk_json_t* paths_arr = csilk_json_get_array(args, "paths");
    const char*         single_path = csilk_json_get_string(args, "path");
    int                 max_symbols = (int)db_get_int(args, "max_symbols");
    if (max_symbols <= 0) {
        max_symbols = 120;
    }
    if (max_symbols > 400) {
        max_symbols = 400;
    }

    const char* paths[20];
    size_t      path_count = 0;
    if (paths_arr && csilk_json_is_array(paths_arr)) {
        size_t n = csilk_json_array_size(paths_arr);
        for (size_t i = 0; i < n && path_count < 20; i++) {
            const csilk_json_t* it = csilk_json_array_get(paths_arr, i);
            const char*         p = it ? csilk_json_string_value(it) : NULL;
            if (p && p[0]) {
                paths[path_count++] = p;
            }
        }
    }
    if (path_count == 0 && single_path && single_path[0]) {
        paths[path_count++] = single_path;
    }
    if (path_count == 0) {
        return ai_tool_json_error("paths (array of 1..20 file paths) or path is required", 0);
    }

    csilk_json_t* files_arr = csilk_json_array();
    bool          allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);

    for (size_t i = 0; i < path_count; i++) {
        csilk_json_t* entry = csilk_json_object();
        char          resolved[PATH_MAX];
        char          err_buf[256] = {0};
        if (coding_resolve_path_ex(ctx->workspace_root,
                                   (const char* const*)ctx->extra_writable_dirs,
                                   ctx->extra_writable_dir_count,
                                   paths[i],
                                   false,
                                   allow_outside,
                                   false,
                                   resolved,
                                   sizeof(resolved),
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
            csilk_json_add_string(entry, "path", paths[i]);
            csilk_json_add_string(entry, "error", err_buf[0] ? err_buf : "invalid path");
            csilk_json_array_append(files_arr, entry);
            continue;
        }
        csilk_json_t* syms = NULL;
        int           total_lines = 0;
        bool          truncated = false;
        if (coding_outline_file(
                resolved, max_symbols, &syms, &total_lines, &truncated, err_buf, sizeof(err_buf)) !=
            0) {
            csilk_json_add_string(entry, "path", make_relative_display(ctx->workspace_root, resolved));
            csilk_json_add_string(entry, "error", err_buf[0] ? err_buf : "outline failed");
            csilk_json_array_append(files_arr, entry);
            continue;
        }
        csilk_json_add_string(entry, "path", make_relative_display(ctx->workspace_root, resolved));
        csilk_json_add_number(entry, "total_lines", (double)total_lines);
        csilk_json_add_bool(entry, "truncated", truncated);
        csilk_json_add_array(entry, "symbols", syms);
        csilk_json_array_append(files_arr, entry);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "files", files_arr);
    csilk_json_add_number(res, "count", (double)path_count);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Registration                                                               */
/* -------------------------------------------------------------------------- */

bool
ai_tool_coding_is_coding_tool(const char* tool_name)
{
    if (!tool_name || !tool_name[0]) {
        return false;
    }
    return strcmp(tool_name, "read_file") == 0 || strcmp(tool_name, "list_dir") == 0 ||
           strcmp(tool_name, "search_files") == 0 || strcmp(tool_name, "find_files") == 0 ||
           strcmp(tool_name, "file_outline") == 0 ||
           strcmp(tool_name, "apply_patch") == 0 || strcmp(tool_name, "shell_exec") == 0 ||
           strcmp(tool_name, "run_checks") == 0 ||
           strcmp(tool_name, "shell_start") == 0 || strcmp(tool_name, "shell_poll") == 0 ||
           strcmp(tool_name, "shell_stop") == 0 || strcmp(tool_name, "view_image") == 0 ||
           strcmp(tool_name, "delegate_task") == 0 || strcmp(tool_name, "spawn_agent") == 0 ||
           strcmp(tool_name, "send_to_agent") == 0 || strcmp(tool_name, "wait_agent") == 0 ||
           strcmp(tool_name, "list_agents") == 0 || strcmp(tool_name, "close_agent") == 0 ||
           strcmp(tool_name, "update_plan") == 0 ||
           strcmp(tool_name, "request_user_input") == 0 ||
           strcmp(tool_name, "list_mcp_resources") == 0 ||
           strcmp(tool_name, "read_mcp_resource") == 0;
}

void
ai_tool_coding_register_all(void)
{
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "path", "string", "File path relative to workspace root");
        ai_schema_add_prop(s, "start_line", "integer", "1-based start line (default 1)");
        ai_schema_add_prop(s, "end_line", "integer", "1-based inclusive end line (optional; default reads 400 lines, up to 2000 lines per call)");
        ai_schema_add_prop(s, "offset", "integer", "Alias for start_line (1-based line offset)");
        ai_schema_add_prop(s, "limit", "integer", "Optional maximum number of lines to read from start_line/offset (default 400, max 2000)");
        static const char* const k_read_modes[] = {"slice", "indentation"};
        ai_schema_add_prop_enum(s, "mode", "Read mode: 'slice' (default) or 'indentation' block extraction", k_read_modes, 2);
        {
            csilk_json_t* rprops = csilk_json_get(s, "properties");
            csilk_json_t* ind_s = ai_schema_create_object();
            ai_schema_add_prop(ind_s, "anchor_line", "integer", "1-based anchor line inside the target block");
            ai_schema_add_prop(ind_s, "max_levels", "integer", "Enclosing indent levels to expand upward (0 = unlimited)");
            ai_schema_add_prop(ind_s, "include_siblings", "boolean", "Include sibling blocks at the target indent level");
            ai_schema_add_prop(ind_s, "include_header", "boolean", "Include contiguous leading doc comments/attributes (default true)");
            ai_schema_add_prop(ind_s, "max_lines", "integer", "Maximum lines returned in indentation mode (default 200)");
            csilk_json_add_object(rprops, "indentation", ind_s);

            csilk_json_t* ranges_prop = csilk_json_object();
            csilk_json_add_string(ranges_prop, "type", "array");
            csilk_json_add_string(ranges_prop, "description", "Optional list of [start_line, end_line] 1-based inclusive slices to read in one call (max 16)");
            csilk_json_t* pair_schema = csilk_json_object();
            csilk_json_add_string(pair_schema, "type", "array");
            csilk_json_t* pair_item = csilk_json_object();
            csilk_json_add_string(pair_item, "type", "integer");
            csilk_json_add_object(pair_schema, "items", pair_item);
            csilk_json_add_object(ranges_prop, "items", pair_schema);
            csilk_json_add_object(rprops, "ranges", ranges_prop);
        }
        ai_schema_add_required(s, "path");
        ai_tool_t t = {
            .name = "read_file",
            .description = "Read a text file in the workspace with 1-based line numbers (default 400 lines, max 2000 lines per call). Supports multi-range slices via `ranges: [[s1,e1],[s2,e2]]`. For large files, prefer file_outline first.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = exec_read_file,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "path", "string", "Directory path relative to workspace root (default .)");
        ai_schema_add_prop(s, "max_depth", "integer", "Traversal depth 1..4 (default 2)");
        ai_schema_add_prop(s, "depth", "integer", "Alias for max_depth");
        ai_schema_add_prop(s, "max_entries", "integer", "Maximum entries to return (default 150)");
        ai_schema_add_prop(s, "limit", "integer", "Alias for max_entries");
        ai_schema_add_prop(s, "offset", "integer", "1-based entry offset for pagination (default 1)");
        ai_tool_t t = {
            .name = "list_dir",
            .description = "List files and subdirectories in the workspace, skipping .git/node_modules/build.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = exec_list_dir,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "pattern", "string", "Search pattern (regex supported when rg is available)");
        ai_schema_add_prop(s, "path", "string", "Subdirectory or file to search (default .)");
        ai_schema_add_prop(s, "glob", "string", "Optional ripgrep glob filter, e.g. *.c");
        ai_schema_add_prop(s, "case_insensitive", "boolean", "Case-insensitive matching");
        ai_schema_add_prop(s, "literal", "boolean", "Treat pattern as a fixed literal string (rg -F)");
        ai_schema_add_prop(s, "files_only", "boolean", "Return matching file paths only (alias for output_mode='files_with_matches')");
        ai_schema_add_prop(s, "multiline", "boolean", "Enable multiline regex matching across line breaks (rg -U --multiline-dotall)");
        static const char* const k_out_modes[] = {"content", "files_with_matches", "count"};
        ai_schema_add_prop_enum(s, "output_mode", "Output mode: 'content' (default), 'files_with_matches', or 'count'", k_out_modes, 3);
        ai_schema_add_prop(s, "context_lines", "integer", "Context lines before/after match (0..5)");
        ai_schema_add_prop(s, "max_results", "integer", "Maximum matches to return (default 50)");
        ai_schema_add_prop(s, "offset", "integer", "Number of initial matches to skip (default 0)");
        static const char* const k_sort_modes[] = {"path", "mtime"};
        ai_schema_add_prop_enum(s, "sort_by", "Sort order: 'path' (default) or 'mtime' (newest first)", k_sort_modes, 2);
        ai_schema_add_required(s, "pattern");
        ai_tool_t t = {
            .name = "search_files",
            .description = "Search for text or regex patterns across files in the workspace. Prefer output_mode='files_with_matches' or 'count' for broad scans; truncated results spill to spill_path.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = exec_search_files,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "pattern", "string", "Glob pattern (e.g. *.c) or case-insensitive substring (default *)");
        ai_schema_add_prop(s, "path", "string", "Subdirectory to search (default .)");
        ai_schema_add_prop(s, "max_results", "integer", "Maximum file paths to return (default 100, max 500)");
        ai_schema_add_prop(s, "include_hidden", "boolean", "Include hidden dotfiles/dirs (still skips .git/node_modules)");
        static const char* const k_fsort_modes[] = {"path", "mtime"};
        ai_schema_add_prop_enum(s, "sort_by", "Sort order: 'path' (default) or 'mtime' (newest first)", k_fsort_modes, 2);
        ai_tool_t t = {
            .name = "find_files",
            .description = "Find files in the workspace by glob pattern or substring, skipping .git/node_modules/build/target/dist.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = exec_find_files,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        csilk_json_t* props = csilk_json_get(s, "properties");
        csilk_json_t* paths_prop = csilk_json_object();
        csilk_json_add_string(paths_prop, "type", "array");
        csilk_json_add_string(paths_prop, "description", "Array of 1..20 relative file paths to outline");
        csilk_json_t* path_item = csilk_json_object();
        csilk_json_add_string(path_item, "type", "string");
        csilk_json_add_object(paths_prop, "items", path_item);
        csilk_json_add_object(props, "paths", paths_prop);
        ai_schema_add_prop(s, "path", "string", "Optional single file path shorthand");
        ai_schema_add_prop(s, "max_symbols", "integer", "Maximum symbols per file (default 120, max 400)");
        ai_tool_t t = {
            .name = "file_outline",
            .description = "Extract fast symbol/section line-range outlines for 1..20 files (C/C++/H, JS/TS/Vue/Svelte, Python, Go, Rust, Markdown, JSON) before ranged read_file calls.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = exec_file_outline,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "path", "string", "Target file path relative to workspace root (optional for *** Begin Patch multi-file patches)");
        ai_schema_add_prop(s, "old_text", "string", "Exact existing text to replace (must be unique unless replace_all=true)");
        ai_schema_add_prop(s, "new_text", "string", "Replacement text (or full content when create_if_missing=true)");
        ai_schema_add_prop(s, "patch", "string", "Unified diff patch (@@ hunks) or Codex multi-file *** Begin Patch / *** End Patch");
        ai_schema_add_prop(s, "create_if_missing", "boolean", "Allow creating a new file when old_text is omitted");
        ai_schema_add_prop(s, "replace_all", "boolean", "Replace all occurrences of old_text");
        ai_schema_add_prop(s, "delete", "boolean", "Delete the single target file specified by path");
        ai_schema_add_prop(s, "dry_run", "boolean", "Validate and return diff preview without modifying files on disk");
        ai_schema_add_prop(s, "best_effort", "boolean", "For multi-file *** Begin Patch: apply valid files and report failed_files instead of rolling back the whole batch");
        ai_schema_add_prop(s, "verify", "string", "Optional shell verification command to run immediately in the sandbox after applying non-dry-run edits");
        ai_schema_add_prop(s, "verify_timeout_ms", "integer", "Timeout in ms for the inline verify command (default 60000, max 180000)");
        ai_tool_t t = {
            .name = "apply_patch",
            .description = "Atomically edit, create, move, or delete workspace files via exact replacement, unified diff, or Codex multi-file patch. Supports optional inline `verify` command and `best_effort` multi-file mode.",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_MEDIUM,
            .is_mutation = true,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = exec_apply_patch,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "command", "string", "Shell command to run via /bin/sh -c");
        ai_schema_add_prop(s, "cwd", "string", "Working directory relative to workspace root");
        ai_schema_add_prop(s, "workdir", "string", "Alias for cwd");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Command timeout in ms (default 30000, max 300000)");
        ai_schema_add_prop(s, "allow_network", "boolean", "Allow network access inside sandbox (default false)");
        ai_schema_add_prop(s, "justification", "string", "Optional short explanation shown during approval prompt");
        static const char* const k_sp_modes[] = {"use_default", "require_escalated"};
        ai_schema_add_prop_enum(s, "sandbox_permissions", "Request escalated unsandboxed execution with approval", k_sp_modes, 2);
        ai_schema_add_required(s, "command");
        ai_tool_t t = {
            .name = "shell_exec",
            .description = "Execute a shell command inside the configured sandbox and return stdout/stderr/exit_code.",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_HIGH,
            .is_mutation = true,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = exec_shell_exec,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        csilk_json_t* props = csilk_json_get(s, "properties");
        csilk_json_t* cmds_prop = csilk_json_object();
        csilk_json_add_string(cmds_prop, "type", "array");
        csilk_json_add_string(cmds_prop, "description", "1..12 independent shell commands to execute concurrently inside the sandbox");
        csilk_json_t* item_s = ai_schema_create_object();
        ai_schema_add_prop(item_s, "name", "string", "Short label for this check");
        ai_schema_add_prop(item_s, "command", "string", "Shell command to run");
        ai_schema_add_prop(item_s, "cwd", "string", "Optional workspace-relative working directory");
        ai_schema_add_prop(item_s, "timeout_ms", "integer", "Per-command timeout in ms (max 180000)");
        ai_schema_add_required(item_s, "command");
        csilk_json_add_object(cmds_prop, "items", item_s);
        csilk_json_add_object(props, "commands", cmds_prop);
        ai_schema_add_prop(s, "concurrency", "integer", "Max concurrent commands (1..8, default 4)");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Default per-command timeout in ms (default 60000, max 180000)");
        static const char* const k_rc_modes[] = {"compact", "full"};
        ai_schema_add_prop_enum(s, "output_mode", "Output verbosity: 'compact' (default, 1-line summary for passing checks) or 'full'", k_rc_modes, 2);
        ai_schema_add_prop(s, "allow_network", "boolean", "Allow network access inside sandbox");
        ai_schema_add_prop(s, "justification", "string", "Optional short explanation shown during approval prompt");
        ai_schema_add_required(s, "commands");
        ai_tool_t t = {
            .name = "run_checks",
            .description = "Run 1..12 independent shell checks concurrently in the sandbox with compact output (1-line PASS summaries, full details only for failures).",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_HIGH,
            .is_mutation = true,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = exec_run_checks,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "explanation", "string", "Optional brief note describing the plan update");
        csilk_json_t* props = csilk_json_get(s, "properties");
        csilk_json_t* plan_prop = csilk_json_object();
        csilk_json_add_string(plan_prop, "type", "array");
        csilk_json_add_string(plan_prop, "description", "Ordered list of plan steps with status");
        csilk_json_t* item_schema = ai_schema_create_object();
        ai_schema_add_prop(item_schema, "step", "string", "Short description of the step");
        static const char* const k_statuses[] = {"pending", "in_progress", "completed"};
        ai_schema_add_prop_enum(item_schema, "status", "Current step status", k_statuses, 3);
        ai_schema_add_required(item_schema, "step");
        ai_schema_add_required(item_schema, "status");
        csilk_json_add_object(plan_prop, "items", item_schema);
        csilk_json_add_object(props, "plan", plan_prop);
        ai_schema_add_required(s, "plan");
        ai_tool_t t = {
            .name = "update_plan",
            .description = "Publish or update a structured multi-step task plan for the user.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = exec_update_plan,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "command", "string", "Long-running shell command to start in the background");
        ai_schema_add_prop(s, "cwd", "string", "Working directory relative to workspace root");
        ai_schema_add_prop(s, "workdir", "string", "Alias for cwd");
        ai_schema_add_prop(s, "allow_network", "boolean", "Allow network access inside sandbox (default false)");
        ai_schema_add_prop(s, "justification", "string", "Optional short explanation shown during approval prompt");
        static const char* const k_sp_start_modes[] = {"use_default", "require_escalated"};
        ai_schema_add_prop_enum(s, "sandbox_permissions", "Request escalated unsandboxed execution with approval", k_sp_start_modes, 2);
        ai_schema_add_prop(s, "tty", "boolean", "Allocate a pseudo-terminal (PTY) for interactive commands/REPLs (default false)");
        ai_schema_add_prop(s, "cols", "integer", "PTY column width (20..500, default 120)");
        ai_schema_add_prop(s, "rows", "integer", "PTY row height (5..200, default 24)");
        ai_schema_add_prop(s, "wait_ms", "integer", "Initial wait for output in ms (default 500, max 10000)");
        ai_schema_add_prop(s, "yield_time_ms", "integer", "Alias for wait_ms");
        ai_schema_add_required(s, "command");
        ai_tool_t t = {
            .name = "shell_start",
            .description = "Start a managed background shell process inside the sandbox and return its proc_id.",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_HIGH,
            .is_mutation = true,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = exec_shell_start,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "proc_id", "string", "Background process id returned by shell_start");
        ai_schema_add_prop(s, "stdin_data", "string", "Optional text to write to the process stdin");
        ai_schema_add_prop(s, "chars", "string", "Alias for stdin_data");
        ai_schema_add_prop(s, "wait_ms", "integer", "How long to wait for new output in ms (default 500, max 10000)");
        ai_schema_add_prop(s, "yield_time_ms", "integer", "Alias for wait_ms");
        ai_schema_add_required(s, "proc_id");
        ai_tool_t t = {
            .name = "shell_poll",
            .description = "Poll new output from a background shell process, optionally sending stdin_data.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = exec_shell_poll,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "proc_id", "string", "Background process id returned by shell_start");
        static const char* const k_sig_modes[] = {"TERM", "INT", "KILL"};
        ai_schema_add_prop_enum(s, "signal", "Signal to send (default TERM)", k_sig_modes, 3);
        ai_schema_add_required(s, "proc_id");
        ai_tool_t t = {
            .name = "shell_stop",
            .description = "Terminate and reap a managed background shell process.",
            .parameters_schema = s,
            .permission = AI_PERM_WRITE,
            .risk = AI_RISK_MEDIUM,
            .is_mutation = true,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = exec_shell_stop,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "path", "string", "Path to PNG, JPEG, GIF, or WEBP image file");
        ai_schema_add_prop(s, "prompt", "string", "Optional question or focus for inspecting the image");
        ai_schema_add_required(s, "path");
        ai_tool_t t = {
            .name = "view_image",
            .description = "Inspect a local image file using the configured Vision-capable model.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = exec_view_image,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "task", "string", "Clear, self-contained sub-task prompt for the bounded subagent");
        static const char* const k_modes[] = {"read-only", "workspace-write"};
        ai_schema_add_prop_enum(s, "mode", "Sandbox mode (default read-only)", k_modes, 2);
        ai_schema_add_prop(s, "max_turns", "integer", "Maximum iterations for the subagent (default 10, max 30)");
        ai_schema_add_prop(s, "model", "string", "Optional model override for the subagent");
        ai_schema_add_prop(s, "role", "string", "Subagent role preset ('auto' or omit to auto-infer from task, or default, explorer, reviewer, worker, custom agent name)");
        static const char* const k_efforts[] = {"auto", "low", "medium", "high"};
        ai_schema_add_prop_enum(s, "reasoning_effort", "Optional reasoning effort override", k_efforts, 4);
        ai_schema_add_prop(s, "background", "boolean", "Run asynchronously in background (default false)");
        ai_schema_add_prop(s, "fork_context", "boolean", "Inherit recent parent conversation context (default false)");
        ai_schema_add_prop(s, "cwd", "string", "Optional workspace-relative subdirectory for the subagent");
        static const char* const k_iso_d[] = {"none", "worktree"};
        ai_schema_add_prop_enum(s, "isolation", "Optional isolation mode ('worktree' creates an isolated detached git worktree)", k_iso_d, 2);
        ai_schema_add_required(s, "task");
        ai_tool_t t = {
            .name = "delegate_task",
            .description = "Delegate a bounded sub-task to a nested coding agent (proactively use for broad exploration, code/security review, or custom specialist tasks; omit role or pass 'auto' to auto-infer).",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = exec_delegate_task,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "task", "string", "Clear, self-contained sub-task prompt");
        ai_schema_add_prop(s, "role", "string", "Subagent role preset ('auto' or omit to auto-infer from task, or default, explorer, reviewer, worker, custom agent name)");
        static const char* const k_modes[] = {"read-only", "workspace-write"};
        ai_schema_add_prop_enum(s, "mode", "Sandbox mode (default from role or read-only)", k_modes, 2);
        ai_schema_add_prop(s, "max_turns", "integer", "Maximum iterations per turn (default 10, max 30)");
        ai_schema_add_prop(s, "model", "string", "Optional model override");
        static const char* const k_efforts[] = {"auto", "low", "medium", "high"};
        ai_schema_add_prop_enum(s, "reasoning_effort", "Optional reasoning effort override", k_efforts, 4);
        ai_schema_add_prop(s, "background", "boolean", "Run asynchronously in background (default true)");
        ai_schema_add_prop(s, "fork_context", "boolean", "Inherit recent parent conversation context (default false)");
        ai_schema_add_prop(s, "cwd", "string", "Optional workspace-relative subdirectory");
        ai_schema_add_prop(s, "tools", "string", "Optional comma-separated tool allowlist override");
        static const char* const k_iso_s[] = {"none", "worktree"};
        ai_schema_add_prop_enum(s, "isolation", "Optional isolation mode ('worktree' creates an isolated detached git worktree)", k_iso_s, 2);
        ai_schema_add_required(s, "task");
        ai_tool_t t = {
            .name = "spawn_agent",
            .description = "Spawn a managed subagent (async by default). Proactively spawn in parallel for independent exploration, review, or multi-part tracks; omit role or pass 'auto' to auto-infer. Collect via wait_agent and close via close_agent.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = exec_spawn_agent,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "agent_id", "string", "Target subagent ID (e.g. sa_1)");
        ai_schema_add_prop(s, "message", "string", "Follow-up prompt (or mid-turn steer if running)");
        ai_schema_add_prop(s, "wait", "boolean", "Wait for turn completion (default true)");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Wait timeout in ms (default 120000, range 100..300000)");
        ai_schema_add_required(s, "agent_id");
        ai_schema_add_required(s, "message");
        ai_tool_t t = {
            .name = "send_to_agent",
            .description = "Send a follow-up turn to an existing subagent, or steer it mid-turn if it is currently running.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = exec_send_to_agent,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "agent_id", "string", "Optional single subagent ID to wait on");
        csilk_json_t* props = csilk_json_get(s, "properties");
        csilk_json_t* ids_prop = csilk_json_object();
        csilk_json_add_string(ids_prop, "type", "array");
        csilk_json_add_string(ids_prop, "description", "Optional array of subagent IDs to wait on (omit to wait on all)");
        csilk_json_t* ids_item = csilk_json_object();
        csilk_json_add_string(ids_item, "type", "string");
        csilk_json_add_object(ids_prop, "items", ids_item);
        csilk_json_add_object(props, "agent_ids", ids_prop);
        ai_schema_add_prop(s, "wait_all", "boolean", "Wait for all target agents (true) or first completion (false); default true");
        ai_schema_add_prop(s, "timeout_ms", "integer", "Wait timeout in ms (default 120000, range 100..300000)");
        ai_tool_t t = {
            .name = "wait_agent",
            .description = "Wait for one or more spawned subagents to finish and return their summaries.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = exec_wait_agent,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "include_defs", "boolean", "Include available built-in and custom agent definitions (default false)");
        ai_tool_t t = {
            .name = "list_agents",
            .description = "List active and recent subagents along with configured limits and optional agent definitions.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = exec_list_agents,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "agent_id", "string", "Target subagent ID or 'all'");
        ai_schema_add_prop(s, "cancel_only", "boolean", "Cancel without removing slot (default false)");
        ai_schema_add_required(s, "agent_id");
        ai_tool_t t = {
            .name = "close_agent",
            .description = "Cancel or close a managed subagent (or 'all') and release its resources.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_LOW,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = exec_close_agent,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        csilk_json_t* props = csilk_json_get(s, "properties");
        csilk_json_t* qs_prop = csilk_json_object();
        csilk_json_add_string(qs_prop, "type", "array");
        csilk_json_add_string(qs_prop, "description", "1 to 3 short clarifying questions for the user");
        csilk_json_t* q_schema = ai_schema_create_object();
        ai_schema_add_prop(q_schema, "id", "string", "Short identifier (default q1..q3)");
        ai_schema_add_prop(q_schema, "header", "string", "Short label shown above the question");
        ai_schema_add_prop(q_schema, "question", "string", "Question text to ask the user");
        csilk_json_t* q_props = csilk_json_get(q_schema, "properties");
        csilk_json_t* opts_prop = csilk_json_object();
        csilk_json_add_string(opts_prop, "type", "array");
        csilk_json_add_string(opts_prop, "description", "Optional suggested choices");
        csilk_json_t* opt_schema = ai_schema_create_object();
        ai_schema_add_prop(opt_schema, "label", "string", "Concise choice label");
        ai_schema_add_prop(opt_schema, "description", "string", "Brief tradeoff or explanation");
        ai_schema_add_required(opt_schema, "label");
        csilk_json_add_object(opts_prop, "items", opt_schema);
        csilk_json_add_object(q_props, "options", opts_prop);
        ai_schema_add_required(q_schema, "question");
        csilk_json_add_object(qs_prop, "items", q_schema);
        csilk_json_add_object(props, "questions", qs_prop);
        ai_schema_add_required(s, "questions");
        ai_tool_t t = {
            .name = "request_user_input",
            .description = "Ask the user 1-3 short clarifying questions (with optional choices) when interactive input is needed.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = false,
            .execute = exec_request_user_input,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "server", "string", "Optional local MCP server name filter");
        ai_tool_t t = {
            .name = "list_mcp_resources",
            .description = "List resources exposed by enabled local MCP servers.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = exec_list_mcp_resources,
        };
        ai_tool_register(&t);
    }
    {
        csilk_json_t* s = ai_schema_create_object();
        ai_schema_add_prop(s, "server", "string", "Local MCP server name");
        ai_schema_add_prop(s, "uri", "string", "Resource URI to read");
        ai_schema_add_required(s, "server");
        ai_schema_add_required(s, "uri");
        ai_tool_t t = {
            .name = "read_mcp_resource",
            .description = "Read a resource by URI from a named local MCP server.",
            .parameters_schema = s,
            .permission = AI_PERM_READ,
            .risk = AI_RISK_READ_ONLY,
            .is_mutation = false,
            .is_coding_tool = true,
            .parallel_safe = true,
            .execute = exec_read_mcp_resource,
        };
        ai_tool_register(&t);
    }
}

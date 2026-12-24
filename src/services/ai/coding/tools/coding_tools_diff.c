#include "services/ai/coding/tools/coding_tools_diff_priv.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/tools/tool_helpers.h"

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

void
coding_diff_lv_free(coding_diff_line_vec_t* lv)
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

bool
coding_diff_lv_push(coding_diff_line_vec_t* lv, const char* s, size_t len)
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

coding_diff_line_vec_t
coding_diff_split_lines(const char* text, bool* had_trailing_nl)
{
    coding_diff_line_vec_t lv = {0};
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
            coding_diff_lv_push(&lv, p, (size_t)(nl - p));
            p = nl + 1;
        } else {
            coding_diff_lv_push(&lv, p, strlen(p));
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
strip_trailing_cr(coding_diff_line_vec_t* lv)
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
join_lines_ex(const coding_diff_line_vec_t* lv, bool trailing_nl, bool use_crlf, size_t* out_len)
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

char*
coding_diff_join_lines(const coding_diff_line_vec_t* lv, bool trailing_nl, size_t* out_len)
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
    coding_diff_line_vec_t ol = coding_diff_split_lines(old_text, NULL);
    coding_diff_line_vec_t nl = coding_diff_split_lines(new_text, NULL);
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
        coding_diff_lv_free(&ol);
        coding_diff_lv_free(&nl);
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

    for (size_t i = ctx_start; i < prefix && diff.len < CODING_DIFF_PREVIEW_MAX_BYTES; i++) {
        tb_append_n(&diff, " ", 1);
        tb_append(&diff, ol.lines[i]);
        tb_append_n(&diff, "\n", 1);
    }
    for (size_t i = prefix; i < old_end && diff.len < CODING_DIFF_PREVIEW_MAX_BYTES; i++) {
        tb_append_n(&diff, "-", 1);
        tb_append(&diff, ol.lines[i]);
        tb_append_n(&diff, "\n", 1);
    }
    for (size_t i = prefix; i < new_end && diff.len < CODING_DIFF_PREVIEW_MAX_BYTES; i++) {
        tb_append_n(&diff, "+", 1);
        tb_append(&diff, nl.lines[i]);
        tb_append_n(&diff, "\n", 1);
    }
    for (size_t i = 0; i < ctx_after && diff.len < CODING_DIFF_PREVIEW_MAX_BYTES; i++) {
        tb_append_n(&diff, " ", 1);
        tb_append(&diff, ol.lines[old_end + i]);
        tb_append_n(&diff, "\n", 1);
    }

    coding_diff_lv_free(&ol);
    coding_diff_lv_free(&nl);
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
match_lines_at(const coding_diff_line_vec_t* orig, size_t at, const coding_diff_line_vec_t* expected, int level)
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
find_anchor_line(const coding_diff_line_vec_t* orig, size_t min_idx, const char* anchor, size_t* out_idx)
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
find_hunk_position(const coding_diff_line_vec_t* orig,
                   size_t            min_idx,
                   size_t            hint_idx,
                   bool              has_hint,
                   const coding_diff_line_vec_t* expected,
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
    coding_diff_line_vec_t orig = coding_diff_split_lines(old_text, &trailing_nl);
    coding_diff_line_vec_t out = {0};
    coding_diff_line_vec_t pl = coding_diff_split_lines(patch, NULL);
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
            coding_diff_lv_free(&orig);
            coding_diff_lv_free(&out);
            coding_diff_lv_free(&pl);
            return -1;
        }

        hunk_count++;
        pi++;
        size_t     hunk_start_pi = pi;
        coding_diff_line_vec_t expected = {0};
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
                coding_diff_lv_push(&expected, hl + 1, strlen(hl + 1));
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
            coding_diff_lv_free(&expected);
            coding_diff_lv_free(&orig);
            coding_diff_lv_free(&out);
            coding_diff_lv_free(&pl);
            return -1;
        }
        coding_diff_lv_free(&expected);

        while (orig_idx < target_idx) {
            coding_diff_lv_push(&out, orig.lines[orig_idx], strlen(orig.lines[orig_idx]));
            orig_idx++;
        }

        for (size_t hi = hunk_start_pi; hi < hunk_end_pi; hi++) {
            const char* hl = pl.lines[hi];
            if (hl[0] == '\\') {
                continue;
            }
            if (hl[0] == ' ') {
                if (orig_idx < orig.count) {
                    coding_diff_lv_push(&out, orig.lines[orig_idx], strlen(orig.lines[orig_idx]));
                } else {
                    coding_diff_lv_push(&out, hl + 1, strlen(hl + 1));
                }
                orig_idx++;
            } else if (hl[0] == '-') {
                orig_idx++;
            } else if (hl[0] == '+') {
                coding_diff_lv_push(&out, hl + 1, strlen(hl + 1));
            }
        }
    }

    if (hunk_count == 0) {
        snprintf(err_buf, err_cap, "patch contains no @@ unified diff hunks");
        coding_diff_lv_free(&orig);
        coding_diff_lv_free(&out);
        coding_diff_lv_free(&pl);
        return -1;
    }

    while (orig_idx < orig.count) {
        coding_diff_lv_push(&out, orig.lines[orig_idx], strlen(orig.lines[orig_idx]));
        orig_idx++;
    }

    bool keep_nl = trailing_nl || (out.count > 0 && strchr(patch, '\n') != NULL);
    *out_new_text = join_lines_ex(&out, keep_nl, had_crlf, out_new_len);
    coding_diff_lv_free(&orig);
    coding_diff_lv_free(&out);
    coding_diff_lv_free(&pl);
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


int64_t
coding_rc_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

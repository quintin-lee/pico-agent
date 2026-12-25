#include "services/ai/coding/tools/coding_tools_diff_internal_priv.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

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

void
coding_tools_diff_priv_strip_trailing_cr(coding_diff_line_vec_t* lv)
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

char*
coding_tools_diff_priv_join_lines_ex(const coding_diff_line_vec_t* lv,
                                     bool                          trailing_nl,
                                     bool                          use_crlf,
                                     size_t*                       out_len)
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
    return coding_tools_diff_priv_join_lines_ex(lv, trailing_nl, false, out_len);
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

#include "services/ai/coding/context/coding_prompts.h"
#include "common/utf8.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define PROMPT_MAX_DISCOVER   64
#define PROMPT_MAX_READ_BYTES 32768
#define PROMPT_MAX_ARGS       16

static void
copy_meta_field(char* dst, size_t cap, const char* src)
{
    pico_utf8_copy(dst, cap, src);
}

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} pr_buf_t;

static void
pr_buf_append_n(pr_buf_t* b, const char* s, size_t n)
{
    if (!b || !s || n == 0) {
        return;
    }
    if (b->len + n + 1 > b->cap) {
        size_t ncap = b->cap == 0 ? 512 : b->cap * 2;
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
pr_buf_append(pr_buf_t* b, const char* s)
{
    if (s) {
        pr_buf_append_n(b, s, strlen(s));
    }
}

static bool
get_pico_home(char* out, size_t cap)
{
    const char* env_home = getenv("PICO_AGENT_HOME");
    if (env_home && env_home[0]) {
        return snprintf(out, cap, "%s", env_home) < (int)cap;
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        return snprintf(out, cap, "%s/.pico-agent", home) < (int)cap;
    }
    return false;
}

static char*
trim_inplace(char* s)
{
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') ||
                     (s[0] == '\'' && s[len - 1] == '\''))) {
        s[len - 1] = '\0';
        s++;
    }
    return s;
}

static char*
read_file_capped(const char* path, size_t max_bytes)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    char* buf = (char*)malloc(max_bytes + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = fread(buf, 1, max_bytes, fp);
    fclose(fp);
    n = pico_utf8_trim_incomplete(buf, n);
    buf[n] = '\0';
    return buf;
}

static const char*
parse_prompt_frontmatter(const char* content, coding_prompt_meta_t* meta)
{
    if (meta) {
        meta->description[0] = '\0';
        meta->argument_hint[0] = '\0';
    }
    if (!content || !content[0]) {
        return "";
    }
    if (strncmp(content, "---\n", 4) != 0 && strncmp(content, "---\r\n", 5) != 0) {
        return content;
    }
    const char* body_start = strchr(content, '\n');
    if (!body_start) {
        return content;
    }
    body_start++;
    const char* p = body_start;
    const char* fm_end = NULL;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      llen = nl ? (size_t)(nl - p) : strlen(p);
        size_t      tlen = llen;
        while (tlen > 0 && (p[tlen - 1] == '\r' || p[tlen - 1] == ' ' || p[tlen - 1] == '\t')) {
            tlen--;
        }
        if (tlen == 3 && strncmp(p, "---", 3) == 0) {
            fm_end = nl ? (nl + 1) : (p + llen);
            break;
        }
        if (meta && llen < 768) {
            char line[768];
            memcpy(line, p, llen);
            line[llen] = '\0';
            char* colon = strchr(line, ':');
            if (colon) {
                *colon = '\0';
                char* k = trim_inplace(line);
                char* v = trim_inplace(colon + 1);
                if (strcasecmp(k, "description") == 0) {
                    pico_utf8_copy(meta->description, sizeof(meta->description), v);
                } else if (strcasecmp(k, "argument-hint") == 0 ||
                           strcasecmp(k, "argument_hint") == 0) {
                    pico_utf8_copy(meta->argument_hint, sizeof(meta->argument_hint), v);
                }
            }
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    if (fm_end) {
        while (*fm_end == '\r' || *fm_end == '\n') {
            fm_end++;
        }
        return fm_end;
    }
    return content;
}

static void
scan_prompts_dir(const char*           dir_path,
                 const char*           source,
                 coding_prompt_meta_t* out,
                 size_t*               count,
                 size_t                max_items)
{
    if (!dir_path || !dir_path[0] || *count >= max_items) {
        return;
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL && *count < max_items) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        size_t nlen = strlen(ent->d_name);
        if (nlen <= 3 || strcmp(ent->d_name + nlen - 3, ".md") != 0) {
            continue;
        }
        char name[128];
        size_t blen = nlen - 3;
        if (blen >= sizeof(name)) {
            continue;
        }
        memcpy(name, ent->d_name, blen);
        name[blen] = '\0';

        bool dup = false;
        for (size_t i = 0; i < *count; i++) {
            if (strcmp(out[i].name, name) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }

        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name) >= (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        char* content = read_file_capped(full, 4096);
        coding_prompt_meta_t* m = &out[*count];
        memset(m, 0, sizeof(*m));
        copy_meta_field(m->name, sizeof(m->name), name);
        copy_meta_field(m->path, sizeof(m->path), full);
        copy_meta_field(m->source, sizeof(m->source), source);
        if (content) {
            (void)parse_prompt_frontmatter(content, m);
            free(content);
        }
        (*count)++;
    }
    closedir(d);
}

static int
cmp_prompt_meta(const void* a, const void* b)
{
    const coding_prompt_meta_t* pa = (const coding_prompt_meta_t*)a;
    const coding_prompt_meta_t* pb = (const coding_prompt_meta_t*)b;
    return strcmp(pa->name, pb->name);
}

size_t
coding_prompts_discover(const char*           workspace_root,
                        coding_prompt_meta_t* out,
                        size_t                max_items)
{
    if (!out || max_items == 0) {
        return 0;
    }
    size_t count = 0;
    char   dir[PATH_MAX];
    if (workspace_root && workspace_root[0]) {
        if (snprintf(dir, sizeof(dir), "%s/.pico-agent/prompts", workspace_root) <
            (int)sizeof(dir)) {
            scan_prompts_dir(dir, "workspace", out, &count, max_items);
        }
        if (snprintf(dir, sizeof(dir), "%s/.codex/prompts", workspace_root) <
            (int)sizeof(dir)) {
            scan_prompts_dir(dir, "workspace", out, &count, max_items);
        }
    }
    char pico_home[PATH_MAX];
    if (get_pico_home(pico_home, sizeof(pico_home))) {
        if (snprintf(dir, sizeof(dir), "%s/prompts", pico_home) < (int)sizeof(dir)) {
            scan_prompts_dir(dir, "user", out, &count, max_items);
        }
    }
    if (!getenv("PICO_AGENT_HOME")) {
        const char* home = getenv("HOME");
        if (home && home[0] &&
            snprintf(dir, sizeof(dir), "%s/.codex/prompts", home) < (int)sizeof(dir)) {
            scan_prompts_dir(dir, "user", out, &count, max_items);
        }
    }
    if (count > 1) {
        qsort(out, count, sizeof(out[0]), cmp_prompt_meta);
    }
    return count;
}

typedef struct {
    char*  pos_args[PROMPT_MAX_ARGS];
    size_t pos_count;
    char*  keys[PROMPT_MAX_ARGS];
    char*  vals[PROMPT_MAX_ARGS];
    size_t kv_count;
} parsed_prompt_args_t;

static void
parsed_prompt_args_free(parsed_prompt_args_t* pa)
{
    for (size_t i = 0; i < pa->pos_count; i++) {
        free(pa->pos_args[i]);
    }
    for (size_t i = 0; i < pa->kv_count; i++) {
        free(pa->keys[i]);
        free(pa->vals[i]);
    }
    memset(pa, 0, sizeof(*pa));
}

static bool
is_valid_arg_key(const char* s, size_t len)
{
    if (len == 0 || (!isalpha((unsigned char)s[0]) && s[0] != '_')) {
        return false;
    }
    for (size_t i = 1; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '_') {
            return false;
        }
    }
    return true;
}

static void
parse_prompt_args(const char* raw, parsed_prompt_args_t* out)
{
    memset(out, 0, sizeof(*out));
    if (!raw || !raw[0]) {
        return;
    }
    const char* p = raw;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        pr_buf_t tok = {0};
        while (*p && !isspace((unsigned char)*p)) {
            if (*p == '"' || *p == '\'') {
                char q = *p++;
                while (*p && *p != q) {
                    if (q == '"' && *p == '\\' && p[1]) {
                        p++;
                    }
                    pr_buf_append_n(&tok, p++, 1);
                }
                if (*p == q) {
                    p++;
                }
            } else if (*p == '\\' && p[1]) {
                p++;
                pr_buf_append_n(&tok, p++, 1);
            } else {
                pr_buf_append_n(&tok, p++, 1);
            }
        }
        if (!tok.data) {
            tok.data = strdup("");
        }
        const char* eq = strchr(tok.data, '=');
        if (eq && is_valid_arg_key(tok.data, (size_t)(eq - tok.data)) &&
            out->kv_count < PROMPT_MAX_ARGS) {
            size_t klen = (size_t)(eq - tok.data);
            out->keys[out->kv_count] = strndup(tok.data, klen);
            out->vals[out->kv_count] = strdup(eq + 1);
            out->kv_count++;
            free(tok.data);
        } else if (out->pos_count < PROMPT_MAX_ARGS) {
            out->pos_args[out->pos_count++] = tok.data;
        } else {
            free(tok.data);
        }
    }
}

char*
coding_prompts_expand(const char* workspace_root,
                      const char* input_line,
                      char*       out_name,
                      size_t      name_cap,
                      char*       err_buf,
                      size_t      err_cap)
{
    if (out_name && name_cap > 0) {
        out_name[0] = '\0';
    }
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!input_line) {
        return NULL;
    }
    const char* p = input_line;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (strncmp(p, "/prompts:", 9) != 0) {
        return NULL;
    }
    p += 9;
    const char* name_start = p;
    while (*p && !isspace((unsigned char)*p)) {
        p++;
    }
    size_t nlen = (size_t)(p - name_start);
    if (nlen == 0 || nlen >= 128) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid prompt template name");
        }
        return NULL;
    }
    char name[128];
    memcpy(name, name_start, nlen);
    name[nlen] = '\0';
    if (out_name && name_cap > 0) {
        snprintf(out_name, name_cap, "%s", name);
    }
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    const char* raw_args = p;

    coding_prompt_meta_t items[PROMPT_MAX_DISCOVER];
    size_t               cnt = coding_prompts_discover(workspace_root, items, PROMPT_MAX_DISCOVER);
    const coding_prompt_meta_t* match = NULL;
    for (size_t i = 0; i < cnt; i++) {
        if (strcmp(items[i].name, name) == 0) {
            match = &items[i];
            break;
        }
    }
    if (!match) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "unknown prompt template: /prompts:%s", name);
        }
        return NULL;
    }

    char* content = read_file_capped(match->path, PROMPT_MAX_READ_BYTES);
    if (!content) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to read prompt template: %s", match->path);
        }
        return NULL;
    }
    const char* body = parse_prompt_frontmatter(content, NULL);

    parsed_prompt_args_t pa;
    parse_prompt_args(raw_args, &pa);

    pr_buf_t out = {0};
    const char* s = body;
    while (*s) {
        if (*s == '$') {
            if (strncmp(s, "$ARGUMENTS", 10) == 0 &&
                !isalnum((unsigned char)s[10]) && s[10] != '_') {
                pr_buf_append(&out, raw_args);
                s += 10;
                continue;
            }
            if (s[1] >= '1' && s[1] <= '9' &&
                !isalnum((unsigned char)s[2]) && s[2] != '_') {
                size_t idx = (size_t)(s[1] - '1');
                if (idx < pa.pos_count) {
                    pr_buf_append(&out, pa.pos_args[idx]);
                }
                s += 2;
                continue;
            }
            if (isalpha((unsigned char)s[1]) || s[1] == '_') {
                const char* ks = s + 1;
                const char* ke = ks;
                while (isalnum((unsigned char)*ke) || *ke == '_') {
                    ke++;
                }
                size_t klen = (size_t)(ke - ks);
                bool   replaced = false;
                for (size_t i = 0; i < pa.kv_count; i++) {
                    if (strlen(pa.keys[i]) == klen && strncmp(pa.keys[i], ks, klen) == 0) {
                        pr_buf_append(&out, pa.vals[i]);
                        replaced = true;
                        break;
                    }
                }
                if (replaced) {
                    s = ke;
                    continue;
                }
            }
        }
        pr_buf_append_n(&out, s++, 1);
    }

    parsed_prompt_args_free(&pa);
    free(content);
    return out.data ? out.data : strdup("");
}

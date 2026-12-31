#include "services/ai/coding/context/coding_skills_priv.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} sk_buf_t;

static void
sk_buf_append_n(sk_buf_t* b, const char* s, size_t n)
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
sk_buf_append(sk_buf_t* b, const char* s)
{
    if (s) {
        sk_buf_append_n(b, s, strlen(s));
    }
}

static void
append_skill_resources(const char* skill_md_path, sk_buf_t* out)
{
    if (!skill_md_path || !skill_md_path[0] || !out) {
        return;
    }
    char dir[PATH_MAX];
    if (snprintf(dir, sizeof(dir), "%s", skill_md_path) >= (int)sizeof(dir)) {
        return;
    }
    char* slash = strrchr(dir, '/');
    if (!slash) {
        return;
    }
    *slash = '\0';

    static const char* const k_subdirs[] = {"scripts", "references", "assets"};
    size_t                   found = 0;
    bool                     header_added = false;
    for (size_t s = 0; s < 3 && found < 24; s++) {
        char sub[PATH_MAX];
        if (snprintf(sub, sizeof(sub), "%s/%s", dir, k_subdirs[s]) >= (int)sizeof(sub)) {
            continue;
        }
        DIR* dp = opendir(sub);
        if (!dp) {
            continue;
        }
        struct dirent* ent;
        while ((ent = readdir(dp)) != NULL && found < 24) {
            if (ent->d_name[0] == '.') {
                continue;
            }
            char fpath[PATH_MAX];
            if (snprintf(fpath, sizeof(fpath), "%s/%s", sub, ent->d_name) >= (int)sizeof(fpath)) {
                continue;
            }
            struct stat st;
            if (stat(fpath, &st) != 0 || !S_ISREG(st.st_mode)) {
                continue;
            }
            if (!header_added) {
                sk_buf_append(out, "\n\n[SKILL RESOURCES]\n");
                header_added = true;
            }
            char line[PATH_MAX];
            snprintf(line, sizeof(line), "- %s/%s\n", k_subdirs[s], ent->d_name);
            sk_buf_append(out, line);
            found++;
        }
        closedir(dp);
    }
}

char*
coding_skills_read_content(const char*          workspace_root,
                           const char*          skill_name,
                           coding_skill_meta_t* out_meta)
{
    if (!skill_name || !skill_name[0]) {
        return NULL;
    }
    coding_skill_meta_t items[CODING_SKILL_MAX_DISCOVER];
    size_t              n = coding_skills_discover(workspace_root, items, CODING_SKILL_MAX_DISCOVER);
    for (size_t i = 0; i < n; i++) {
        if (strcasecmp(items[i].name, skill_name) == 0) {
            if (out_meta) {
                *out_meta = items[i];
            }
            char* body =
                coding_skills_priv_read_file_capped(items[i].path, CODING_SKILL_MAX_READ_BYTES);
            if (!body) {
                return NULL;
            }
            sk_buf_t sb = {0};
            sk_buf_append(&sb, body);
            free(body);
            append_skill_resources(items[i].path, &sb);
            return sb.data;
        }
    }
    return NULL;
}

char*
coding_skills_build_l1_prompt(const char* workspace_root)
{
    coding_skill_meta_t items[CODING_SKILL_MAX_DISCOVER];
    size_t              n = coding_skills_discover(workspace_root, items, CODING_SKILL_MAX_DISCOVER);
    if (n == 0) {
        return NULL;
    }
    sk_buf_t sb = {0};
    size_t   emitted = 0;
    for (size_t i = 0; i < n; i++) {
        if (!items[i].allow_implicit_invocation) {
            continue;
        }
        if (emitted == 0) {
            sk_buf_append(&sb,
                          "\n\n[AVAILABLE LOCAL SKILLS]\n"
                          "Call `use_skill(skill_name)` when matched or `$skill-name` is mentioned:\n");
        }
        const char* desc = items[i].short_description[0]
                               ? items[i].short_description
                               : (items[i].description[0] ? items[i].description : "Local SKILL.md");
        size_t name_len = coding_skills_priv_utf8_prefix_len(items[i].name, 127);
        size_t src_len  = coding_skills_priv_utf8_prefix_len(items[i].source, 31);
        size_t desc_len = coding_skills_priv_utf8_prefix_len(desc, 180);
        bool   trunc    = desc[desc_len] != '\0';
        char   line[512];
        snprintf(line,
                 sizeof(line),
                 "- %.*s [%.*s]: %.*s%s\n",
                 (int)name_len,
                 items[i].name,
                 (int)src_len,
                 items[i].source,
                 (int)desc_len,
                 desc,
                 trunc ? "..." : "");
        sk_buf_append(&sb, line);
        emitted++;
    }
    return emitted > 0 ? sb.data : NULL;
}

static bool
is_skill_boundary(unsigned char c)
{
    return c == '\0' || isspace(c) || c == ',' || c == '.' || c == ';' || c == ':' ||
           c == '!' || c == '?' || c == ')' || c == ']' || c == '}' || c == '"' || c == '\'';
}

static bool
is_skill_char(unsigned char c)
{
    return isalnum(c) || c == '-' || c == '_';
}

char*
coding_skills_expand_dollar_mentions(const char* workspace_root,
                                     const char* prompt,
                                     char*       out_attached,
                                     size_t      attached_cap)
{
    if (out_attached && attached_cap > 0) {
        out_attached[0] = '\0';
    }
    if (!prompt || !prompt[0]) {
        return prompt ? strdup(prompt) : NULL;
    }
    if (!strchr(prompt, '$')) {
        return strdup(prompt);
    }

    coding_skill_meta_t items[CODING_SKILL_MAX_DISCOVER];
    size_t              n = coding_skills_discover(workspace_root, items, CODING_SKILL_MAX_DISCOVER);
    if (n == 0) {
        return strdup(prompt);
    }

    bool     attached[CODING_SKILL_MAX_DISCOVER];
    memset(attached, 0, sizeof(attached));
    sk_buf_t extra = {0};
    sk_buf_t names = {0};
    size_t   total_extra = 0;

    for (const char* p = prompt; *p; p++) {
        if (*p != '$') {
            continue;
        }
        if (p > prompt && !is_skill_boundary((unsigned char)p[-1])) {
            continue;
        }
        const char* start = p + 1;
        const char* end = start;
        while (*end && is_skill_char((unsigned char)*end)) {
            end++;
        }
        size_t tlen = (size_t)(end - start);
        if (tlen == 0 || tlen >= 128 || !is_skill_boundary((unsigned char)*end)) {
            continue;
        }
        char tok[128];
        memcpy(tok, start, tlen);
        tok[tlen] = '\0';

        for (size_t i = 0; i < n; i++) {
            if (attached[i] || strcasecmp(items[i].name, tok) != 0) {
                continue;
            }
            size_t budget = (CODING_SKILL_MENTION_MAX_TOT > total_extra)
                                ? (CODING_SKILL_MENTION_MAX_TOT - total_extra)
                                : 0;
            if (budget < 128) {
                break;
            }
            char* content = coding_skills_priv_read_file_capped(items[i].path, budget);
            if (!content || !content[0]) {
                free(content);
                break;
            }
            attached[i] = true;
            char hdr[256];
            snprintf(hdr, sizeof(hdr), "\n\n[INVOKED SKILL: %s]\n", items[i].name);
            sk_buf_append(&extra, hdr);
            sk_buf_append(&extra, content);
            append_skill_resources(items[i].path, &extra);
            total_extra += strlen(hdr) + strlen(content);
            free(content);

            if (names.len > 0) {
                sk_buf_append(&names, ", ");
            }
            sk_buf_append(&names, items[i].name);
            break;
        }
        p = end - 1;
    }

    if (names.data && out_attached && attached_cap > 0) {
        snprintf(out_attached, attached_cap, "%s", names.data);
    }
    free(names.data);

    if (!extra.data || extra.len == 0) {
        free(extra.data);
        return strdup(prompt);
    }

    sk_buf_t out = {0};
    sk_buf_append(&out, prompt);
    sk_buf_append(&out, extra.data);
    free(extra.data);
    return out.data ? out.data : strdup(prompt);
}

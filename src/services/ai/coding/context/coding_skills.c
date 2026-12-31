#include "services/ai/coding/context/coding_skills_priv.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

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

char*
coding_skills_priv_read_file_capped(const char* path, size_t max_bytes)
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
    buf[n] = '\0';
    /* Avoid leaving a clipped multi-byte UTF-8 sequence at the read cap. */
    buf[coding_skills_priv_utf8_prefix_len(buf, n)] = '\0';
    return buf;
}

static void
strip_yaml_comment_inplace(char* s)
{
    if (!s) {
        return;
    }
    char quote = '\0';
    for (char* p = s; *p; p++) {
        if (quote) {
            if (*p == '\\' && p[1] && quote == '"') {
                p++;
                continue;
            }
            if (*p == quote) {
                quote = '\0';
            }
        } else if (*p == '"' || *p == '\'') {
            quote = *p;
        } else if (*p == '#' && (p == s || isspace((unsigned char)p[-1]))) {
            *p = '\0';
            break;
        }
    }
}

static void
parse_skill_openai_yaml(const char* skill_dir, coding_skill_meta_t* meta)
{
    if (!skill_dir || !skill_dir[0] || !meta) {
        return;
    }
    char ypath[PATH_MAX];
    if (snprintf(ypath, sizeof(ypath), "%s/agents/openai.yaml", skill_dir) >= (int)sizeof(ypath)) {
        return;
    }
    char* content = coding_skills_priv_read_file_capped(ypath, 16384);
    if (!content) {
        return;
    }
    char* p = content;
    while (p && *p) {
        char* nl = strchr(p, '\n');
        if (nl) {
            *nl = '\0';
        }
        size_t llen = strlen(p);
        if (llen > 0 && p[llen - 1] == '\r') {
            p[--llen] = '\0';
        }
        strip_yaml_comment_inplace(p);
        char* line = p;
        while (*line && isspace((unsigned char)*line)) {
            line++;
        }
        if (strncmp(line, "display_name:", 13) == 0) {
            char* val = trim_inplace(line + 13);
            if (val[0]) {
                coding_skills_priv_utf8_copy(meta->display_name, sizeof(meta->display_name), val);
            }
        } else if (strncmp(line, "short_description:", 18) == 0) {
            char* val = trim_inplace(line + 18);
            if (val[0]) {
                coding_skills_priv_utf8_copy(
                    meta->short_description, sizeof(meta->short_description), val);
            }
        } else if (strncmp(line, "default_prompt:", 15) == 0) {
            char* val = trim_inplace(line + 15);
            if (val[0]) {
                coding_skills_priv_utf8_copy(meta->default_prompt, sizeof(meta->default_prompt), val);
            }
        } else if (strncmp(line, "allow_implicit_invocation:", 26) == 0) {
            char* val = trim_inplace(line + 26);
            if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 ||
                strcasecmp(val, "no") == 0) {
                meta->allow_implicit_invocation = false;
            } else if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 ||
                       strcasecmp(val, "yes") == 0) {
                meta->allow_implicit_invocation = true;
            }
        }
        p = nl ? (nl + 1) : NULL;
    }
    free(content);
}

static void
parse_skill_frontmatter(const char*          content,
                        const char*          dir_name,
                        coding_skill_meta_t* meta)
{
    coding_skills_priv_utf8_copy(meta->name, sizeof(meta->name), dir_name ? dir_name : "");
    meta->description[0] = '\0';
    meta->allow_implicit_invocation = true;
    if (!content || !content[0]) {
        return;
    }

    char* copy = strdup(content);
    if (!copy) {
        return;
    }

    char* p = copy;
    if (strncmp(p, "---\n", 4) == 0 || strncmp(p, "---\r\n", 5) == 0) {
        p = strchr(p, '\n');
        if (p) {
            p++;
        }
        while (p && *p) {
            char* nl = strchr(p, '\n');
            if (nl) {
                *nl = '\0';
            }
            size_t llen = strlen(p);
            if (llen > 0 && p[llen - 1] == '\r') {
                p[--llen] = '\0';
            }
            if (strcmp(p, "---") == 0) {
                p = nl ? (nl + 1) : NULL;
                break;
            }
            if (strncmp(p, "name:", 5) == 0) {
                char* val = trim_inplace(p + 5);
                if (val[0]) {
                    coding_skills_priv_utf8_copy(meta->name, sizeof(meta->name), val);
                }
            } else if (strncmp(p, "description:", 12) == 0) {
                char* val = trim_inplace(p + 12);
                if (val[0]) {
                    coding_skills_priv_utf8_copy(
                        meta->description, sizeof(meta->description), val);
                }
            }
            p = nl ? (nl + 1) : NULL;
        }
    }

    if (!meta->description[0] && p) {
        while (*p) {
            char* nl = strchr(p, '\n');
            if (nl) {
                *nl = '\0';
            }
            char* trimmed = trim_inplace(p);
            while (*trimmed == '#') {
                trimmed++;
            }
            trimmed = trim_inplace(trimmed);
            if (trimmed[0]) {
                coding_skills_priv_utf8_copy(
                    meta->description, sizeof(meta->description), trimmed);
                break;
            }
            if (!nl) {
                break;
            }
            p = nl + 1;
        }
    }

    free(copy);
}

static bool
skill_name_exists(const coding_skill_meta_t* items, size_t count, const char* name)
{
    for (size_t i = 0; i < count; i++) {
        if (strcasecmp(items[i].name, name) == 0) {
            return true;
        }
    }
    return false;
}

static void
scan_skills_dir(const char*          base_dir,
                const char*          source,
                coding_skill_meta_t* out,
                size_t*              count,
                size_t               max_items)
{
    if (!base_dir || !base_dir[0] || *count >= max_items) {
        return;
    }
    DIR* dir = opendir(base_dir);
    if (!dir) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(dir)) != NULL && *count < max_items) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        char skill_md[PATH_MAX];
        if (snprintf(skill_md, sizeof(skill_md), "%s/%s/SKILL.md", base_dir, ent->d_name) >=
            (int)sizeof(skill_md)) {
            continue;
        }
        struct stat st;
        if (stat(skill_md, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        char*               content = coding_skills_priv_read_file_capped(skill_md, 4096);
        coding_skill_meta_t meta;
        memset(&meta, 0, sizeof(meta));
        parse_skill_frontmatter(content, ent->d_name, &meta);
        free(content);
        if (!meta.name[0] || skill_name_exists(out, *count, meta.name)) {
            continue;
        }
        char skill_dir[PATH_MAX];
        if (snprintf(skill_dir, sizeof(skill_dir), "%s/%s", base_dir, ent->d_name) <
            (int)sizeof(skill_dir)) {
            parse_skill_openai_yaml(skill_dir, &meta);
        }
        snprintf(meta.path, sizeof(meta.path), "%s", skill_md);
        snprintf(meta.source, sizeof(meta.source), "%s", source ? source : "user");
        out[(*count)++] = meta;
    }
    closedir(dir);
}

static bool
dir_has_git(const char* dir)
{
    char p[PATH_MAX];
    if (snprintf(p, sizeof(p), "%s/.git", dir) >= (int)sizeof(p)) {
        return false;
    }
    struct stat st;
    return stat(p, &st) == 0;
}

static bool
find_git_root_for_skills(const char* ws_real, char* out_root, size_t cap)
{
    char cur[PATH_MAX];
    if (snprintf(cur, sizeof(cur), "%s", ws_real) >= (int)sizeof(cur)) {
        return false;
    }
    for (int depth = 0; depth < 32; depth++) {
        if (dir_has_git(cur)) {
            return snprintf(out_root, cap, "%s", cur) < (int)cap;
        }
        char* slash = strrchr(cur, '/');
        if (!slash) {
            break;
        }
        if (slash == cur) {
            if (cur[1] == '\0') {
                break;
            }
            cur[1] = '\0';
        } else {
            *slash = '\0';
        }
    }
    return false;
}

size_t
coding_skills_discover(const char*          workspace_root,
                       coding_skill_meta_t* out,
                       size_t               max_items)
{
    if (!out || max_items == 0) {
        return 0;
    }
    size_t count = 0;

    if (workspace_root && workspace_root[0]) {
        char        ws_real[PATH_MAX];
        const char* start_dir = realpath(workspace_root, ws_real) ? ws_real : workspace_root;
        char        git_root[PATH_MAX] = {0};
        bool        has_git = find_git_root_for_skills(start_dir, git_root, sizeof(git_root));
        char        cur[PATH_MAX];
        if (snprintf(cur, sizeof(cur), "%s", start_dir) < (int)sizeof(cur)) {
            for (int depth = 0; depth < 32; depth++) {
                char d[PATH_MAX];
                if (snprintf(d, sizeof(d), "%s/.agents/skills", cur) < (int)sizeof(d)) {
                    scan_skills_dir(d, "workspace", out, &count, max_items);
                }
                if (snprintf(d, sizeof(d), "%s/.pico-agent/skills", cur) < (int)sizeof(d)) {
                    scan_skills_dir(d, "workspace", out, &count, max_items);
                }
                if (snprintf(d, sizeof(d), "%s/.codex/skills", cur) < (int)sizeof(d)) {
                    scan_skills_dir(d, "workspace", out, &count, max_items);
                }
                if (!has_git || strcmp(cur, git_root) == 0) {
                    break;
                }
                char* slash = strrchr(cur, '/');
                if (!slash) {
                    break;
                }
                if (slash == cur) {
                    if (cur[1] == '\0') {
                        break;
                    }
                    cur[1] = '\0';
                } else {
                    *slash = '\0';
                }
            }
        }
    }

    char pico_home[PATH_MAX];
    if (get_pico_home(pico_home, sizeof(pico_home))) {
        char d[PATH_MAX];
        if (snprintf(d, sizeof(d), "%s/skills", pico_home) < (int)sizeof(d)) {
            scan_skills_dir(d, "user", out, &count, max_items);
        }
    }

    if (!getenv("PICO_AGENT_HOME")) {
        const char* home = getenv("HOME");
        if (home && home[0]) {
            char d[PATH_MAX];
            if (snprintf(d, sizeof(d), "%s/.agents/skills", home) < (int)sizeof(d)) {
                scan_skills_dir(d, "user", out, &count, max_items);
            }
            if (snprintf(d, sizeof(d), "%s/.codex/skills", home) < (int)sizeof(d)) {
                scan_skills_dir(d, "user", out, &count, max_items);
            }
        }
    }
    return count;
}

#include "cli/app_server/host/thread_host_ext_priv.h"
#include "services/ai/coding/context/coding_skills.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define TH_SKILL_MAX_BYTES 32768

bool
th_is_safe_skill_name(const char* name)
{
    if (!name || !name[0]) return false;
    size_t len = strlen(name);
    if (len > 64) return false;
    if (!isalnum((unsigned char)name[0])) return false;
    if (strstr(name, "..") != NULL) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!(isalnum(c) || c == '-' || c == '_' || c == '.')) return false;
    }
    return true;
}

int
th_ensure_dir_0700(const char* path, char* err_buf, size_t err_cap)
{
    if (!path || !path[0]) {
        snprintf(err_buf, err_cap, "invalid directory path");
        return -1;
    }
    char tmp[PATH_MAX];
    int wn = snprintf(tmp, sizeof(tmp), "%s", path);
    if (wn < 0 || wn >= (int)sizeof(tmp)) {
        snprintf(err_buf, err_cap, "directory path too long");
        return -1;
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        struct stat st;
        if (lstat(tmp, &st) != 0) {
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
                snprintf(err_buf, err_cap, "mkdir failed: %s", strerror(errno));
                return -1;
            }
        }
        *p = '/';
    }
    struct stat st;
    if (lstat(tmp, &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            snprintf(err_buf, err_cap, "refusing symlink directory");
            return -1;
        }
        if (!S_ISDIR(st.st_mode)) {
            snprintf(err_buf, err_cap, "path exists and is not a directory");
            return -1;
        }
        return 0;
    }
    if (mkdir(tmp, 0700) != 0) {
        snprintf(err_buf, err_cap, "mkdir failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static bool
is_symlink_if_exists(const char* path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
}

int
th_write_file_atomic_0600(const char* path, const char* content, size_t len, char* err_buf, size_t err_cap)
{
    if (!path || !path[0]) {
        snprintf(err_buf, err_cap, "invalid file path");
        return -1;
    }
    if (is_symlink_if_exists(path)) {
        snprintf(err_buf, err_cap, "refusing to overwrite symlink");
        return -1;
    }
    char tmp[PATH_MAX + 32];
    int wn = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (wn < 0 || wn >= (int)sizeof(tmp)) {
        snprintf(err_buf, err_cap, "temp path too long");
        return -1;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        (void)unlink(tmp);
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    }
    if (fd < 0) {
        snprintf(err_buf, err_cap, "failed to create temp file: %s", strerror(errno));
        return -1;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, content + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            snprintf(err_buf, err_cap, "write failed: %s", strerror(errno));
            close(fd);
            (void)unlink(tmp);
            return -1;
        }
        off += (size_t)w;
    }
    if (fsync(fd) != 0 || close(fd) != 0) {
        snprintf(err_buf, err_cap, "flush failed: %s", strerror(errno));
        (void)unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        snprintf(err_buf, err_cap, "rename failed: %s", strerror(errno));
        (void)unlink(tmp);
        return -1;
    }
    (void)chmod(path, 0600);
    return 0;
}

int
th_skill_write_atomic(const char* skills_root,
                      const char* skill_name,
                      const char* skill_md,
                      const char* openai_yaml,
                      char*       err_buf,
                      size_t      err_cap)
{
    if (!th_is_safe_skill_name(skill_name)) {
        snprintf(err_buf, err_cap, "invalid skill name");
        return -1;
    }
    if (!skill_md || !skill_md[0]) {
        snprintf(err_buf, err_cap, "skill content is required");
        return -1;
    }
    size_t md_len = strlen(skill_md);
    if (md_len > TH_SKILL_MAX_BYTES) {
        snprintf(err_buf, err_cap, "skill content exceeds 32KB limit");
        return -1;
    }
    if (th_ensure_dir_0700(skills_root, err_buf, err_cap) != 0) return -1;

    char sdir[PATH_MAX];
    int wn = snprintf(sdir, sizeof(sdir), "%s/%s", skills_root, skill_name);
    if (wn < 0 || wn >= (int)sizeof(sdir)) {
        snprintf(err_buf, err_cap, "skill path too long");
        return -1;
    }
    if (th_ensure_dir_0700(sdir, err_buf, err_cap) != 0) return -1;

    char md_path[PATH_MAX];
    wn = snprintf(md_path, sizeof(md_path), "%s/SKILL.md", sdir);
    if (wn < 0 || wn >= (int)sizeof(md_path)) {
        snprintf(err_buf, err_cap, "SKILL.md path too long");
        return -1;
    }
    if (th_write_file_atomic_0600(md_path, skill_md, md_len, err_buf, err_cap) != 0) return -1;

    if (openai_yaml && openai_yaml[0]) {
        char adir[PATH_MAX];
        char ypath[PATH_MAX];
        if (snprintf(adir, sizeof(adir), "%s/agents", sdir) < (int)sizeof(adir) &&
            th_ensure_dir_0700(adir, err_buf, err_cap) == 0 &&
            snprintf(ypath, sizeof(ypath), "%s/openai.yaml", adir) < (int)sizeof(ypath)) {
            if (th_write_file_atomic_0600(ypath, openai_yaml, strlen(openai_yaml), err_buf, err_cap) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

int
th_skill_remove_safe(const char* skills_root, const char* skill_name, char* err_buf, size_t err_cap)
{
    if (!th_is_safe_skill_name(skill_name)) {
        snprintf(err_buf, err_cap, "invalid skill name");
        return -1;
    }
    char sdir[PATH_MAX];
    int wn = snprintf(sdir, sizeof(sdir), "%s/%s", skills_root, skill_name);
    if (wn < 0 || wn >= (int)sizeof(sdir)) {
        snprintf(err_buf, err_cap, "skill path too long");
        return -1;
    }
    struct stat st;
    if (lstat(sdir, &st) != 0) {
        snprintf(err_buf, err_cap, "skill not found");
        return -2;
    }
    if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
        snprintf(err_buf, err_cap, "refusing symlink or non-directory skill path");
        return -1;
    }
    char ypath[PATH_MAX], adir[PATH_MAX], md_path[PATH_MAX];
    if (snprintf(ypath, sizeof(ypath), "%s/agents/openai.yaml", sdir) < (int)sizeof(ypath)) {
        if (is_symlink_if_exists(ypath)) {
            snprintf(err_buf, err_cap, "refusing symlink openai.yaml");
            return -1;
        }
        (void)unlink(ypath);
    }
    if (snprintf(adir, sizeof(adir), "%s/agents", sdir) < (int)sizeof(adir)) {
        if (!is_symlink_if_exists(adir)) (void)rmdir(adir);
    }
    if (snprintf(md_path, sizeof(md_path), "%s/SKILL.md", sdir) < (int)sizeof(md_path)) {
        if (is_symlink_if_exists(md_path)) {
            snprintf(err_buf, err_cap, "refusing symlink SKILL.md");
            return -1;
        }
        (void)unlink(md_path);
    }
    (void)rmdir(sdir);
    return 0;
}

static bool
path_has_prefix(const char* path, const char* prefix)
{
    if (!path || !prefix || !prefix[0]) return false;
    size_t plen = strlen(prefix);
    return strncmp(path, prefix, plen) == 0 && (path[plen] == '/' || path[plen] == '\0');
}

static csilk_json_t*
skill_meta_to_json(thread_host_t* h, const char* proj_path, const coding_skill_meta_t* m)
{
    char user_root[PATH_MAX] = {0};
    char ws_agents[PATH_MAX] = {0};
    char ws_pico[PATH_MAX] = {0};
    snprintf(user_root, sizeof(user_root), "%.*s/skills", (int)(sizeof(user_root) - 8), h->pico_home);
    if (proj_path && proj_path[0]) {
        snprintf(ws_agents, sizeof(ws_agents), "%.*s/.agents/skills", (int)(sizeof(ws_agents) - 16), proj_path);
        snprintf(ws_pico, sizeof(ws_pico), "%.*s/.pico-agent/skills", (int)(sizeof(ws_pico) - 20), proj_path);
    }
    bool editable = path_has_prefix(m->path, user_root) ||
                    path_has_prefix(m->path, ws_agents) ||
                    path_has_prefix(m->path, ws_pico);

    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "name", m->name);
    csilk_json_add_string(o, "description", m->description);
    csilk_json_add_string(o, "displayName", m->display_name);
    csilk_json_add_string(o, "shortDescription", m->short_description);
    csilk_json_add_string(o, "defaultPrompt", m->default_prompt);
    csilk_json_add_bool(o, "allowImplicitInvocation", m->allow_implicit_invocation);
    csilk_json_add_string(o, "path", m->path);
    csilk_json_add_string(o, "source", m->source);
    csilk_json_add_bool(o, "editable", editable);
    return o;
}

static void
append_yaml_quoted(char* out, size_t cap, const char* key, const char* val)
{
    if (!val || !val[0]) return;
    size_t len = strlen(out);
    if (len + 64 >= cap) return;
    int wn = snprintf(out + len, cap - len, "  %s: \"", key);
    if (wn < 0 || len + (size_t)wn >= cap) return;
    len += (size_t)wn;
    for (const char* p = val; *p && len + 4 < cap; p++) {
        if (*p == '"' || *p == '\\') {
            out[len++] = '\\';
            out[len++] = *p;
        } else if (*p == '\n' || *p == '\r') {
            out[len++] = ' ';
        } else {
            out[len++] = *p;
        }
    }
    if (len + 3 < cap) {
        out[len++] = '"';
        out[len++] = '\n';
        out[len] = '\0';
    }
}

void
th_handle_skills_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err);
        return;
    }
    coding_skill_meta_t items[CODING_SKILL_DISCOVER_MAX];
    size_t cnt = coding_skills_discover(has_proj ? t.cwd : NULL, items, CODING_SKILL_DISCOVER_MAX);
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_array_append(arr, skill_meta_to_json(h, has_proj ? t.proj_path : NULL, &items[i]));
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "skills", arr);
    th_send_result(h, id_node, res);
}

void
th_handle_skills_read(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!th_is_safe_skill_name(name)) {
        th_send_error(h, id_node, -32602, "valid skill name is required");
        return;
    }
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err);
        return;
    }
    coding_skill_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    char* content = coding_skills_read_content(has_proj ? t.cwd : NULL, name, &meta);
    if (!content) {
        th_send_error(h, id_node, -32004, "skill not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "skill", skill_meta_to_json(h, has_proj ? t.proj_path : NULL, &meta));
    csilk_json_add_string(res, "content", content);
    free(content);
    th_send_result(h, id_node, res);
}

void
th_handle_skills_save(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    const char* scope = params ? csilk_json_get_string(params, "scope") : NULL;
    const char* desc = params ? csilk_json_get_string(params, "description") : NULL;
    const char* content = params ? csilk_json_get_string(params, "content") : NULL;
    const char* disp = params ? csilk_json_get_string(params, "displayName") : NULL;
    const char* sdesc = params ? csilk_json_get_string(params, "shortDescription") : NULL;
    const char* dprompt = params ? csilk_json_get_string(params, "defaultPrompt") : NULL;
    bool has_implicit = params && csilk_json_get(params, "allowImplicitInvocation") != NULL;
    bool allow_implicit = has_implicit ? (csilk_json_get_bool(params, "allowImplicitInvocation") != 0) : true;

    if (!th_is_safe_skill_name(name)) {
        th_send_error(h, id_node, -32602, "invalid skill name");
        return;
    }
    if (!content || !content[0]) {
        th_send_error(h, id_node, -32602, "content is required");
        return;
    }
    bool is_ws = (scope && strcmp(scope, "workspace") == 0);
    if (scope && !is_ws && strcmp(scope, "user") != 0) {
        th_send_error(h, id_node, -32602, "scope must be 'user' or 'workspace'");
        return;
    }
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err);
        return;
    }
    if (is_ws) {
        if (!has_proj) {
            th_send_error(h, id_node, -32602, "projectId is required for workspace skill");
            return;
        }
        if (t.sandbox == AI_SANDBOX_READ_ONLY) {
            th_send_error(h, id_node, -32003, "cannot write workspace skill in read-only sandbox");
            return;
        }
    }
    char skills_root[PATH_MAX];
    int rn = is_ws ? snprintf(skills_root, sizeof(skills_root), "%s/.agents/skills", t.proj_path)
                   : snprintf(skills_root, sizeof(skills_root), "%s/skills", h->pico_home);
    if (rn < 0 || rn >= (int)sizeof(skills_root)) {
        th_send_error(h, id_node, -32602, "skills path too long");
        return;
    }

    char* final_md = NULL;
    if (strncmp(content, "---\n", 4) == 0 || strncmp(content, "---\r\n", 5) == 0) {
        final_md = strdup(content);
    } else {
        size_t flen = strlen(content) + 1024;
        final_md = (char*)malloc(flen);
        if (final_md) {
            char clean_desc[512] = {0};
            if (desc && desc[0]) {
                size_t j = 0;
                for (size_t i = 0; desc[i] && j + 1 < sizeof(clean_desc); i++) {
                    clean_desc[j++] = (desc[i] == '\n' || desc[i] == '\r') ? ' ' : desc[i];
                }
            }
            snprintf(final_md, flen, "---\nname: %s\ndescription: %s\n---\n\n%s",
                     name, clean_desc[0] ? clean_desc : name, content);
        }
    }
    if (!final_md) {
        th_send_error(h, id_node, -32000, "out of memory");
        return;
    }

    char yaml_buf[2048] = {0};
    if ((disp && disp[0]) || (sdesc && sdesc[0]) || (dprompt && dprompt[0]) || (has_implicit && !allow_implicit)) {
        snprintf(yaml_buf, sizeof(yaml_buf), "interface:\n");
        append_yaml_quoted(yaml_buf, sizeof(yaml_buf), "display_name", disp);
        append_yaml_quoted(yaml_buf, sizeof(yaml_buf), "short_description", sdesc);
        append_yaml_quoted(yaml_buf, sizeof(yaml_buf), "default_prompt", dprompt);
        if (has_implicit && !allow_implicit) {
            size_t yl = strlen(yaml_buf);
            snprintf(yaml_buf + yl, sizeof(yaml_buf) - yl, "policy:\n  allow_implicit_invocation: false\n");
        }
    }
    int wrc = th_skill_write_atomic(skills_root, name, final_md, yaml_buf[0] ? yaml_buf : NULL, err, sizeof(err));
    free(final_md);
    if (wrc != 0) {
        th_send_error(h, id_node, -32602, err[0] ? err : "failed to save skill");
        return;
    }
    coding_skill_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    char* chk = coding_skills_read_content(has_proj ? t.cwd : NULL, name, &meta);
    free(chk);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_object(res, "skill", skill_meta_to_json(h, has_proj ? t.proj_path : NULL, &meta));
    th_send_result(h, id_node, res);
}

void
th_handle_skills_delete(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    const char* scope = params ? csilk_json_get_string(params, "scope") : NULL;
    if (!th_is_safe_skill_name(name)) {
        th_send_error(h, id_node, -32602, "invalid skill name");
        return;
    }
    bool is_ws = (scope && strcmp(scope, "workspace") == 0);
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err);
        return;
    }
    if (is_ws) {
        if (!has_proj) {
            th_send_error(h, id_node, -32602, "projectId is required for workspace skill");
            return;
        }
        if (t.sandbox == AI_SANDBOX_READ_ONLY) {
            th_send_error(h, id_node, -32003, "cannot delete workspace skill in read-only sandbox");
            return;
        }
    }
    char skills_root[PATH_MAX];
    int rn = is_ws ? snprintf(skills_root, sizeof(skills_root), "%s/.agents/skills", t.proj_path)
                   : snprintf(skills_root, sizeof(skills_root), "%s/skills", h->pico_home);
    if (rn < 0 || rn >= (int)sizeof(skills_root)) {
        th_send_error(h, id_node, -32602, "skills path too long");
        return;
    }
    int rc = th_skill_remove_safe(skills_root, name, err, sizeof(err));
    if (rc == -2) {
        th_send_error(h, id_node, -32004, err[0] ? err : "skill not found");
        return;
    }
    if (rc != 0) {
        th_send_error(h, id_node, -32602, err[0] ? err : "failed to delete skill");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

#include "cli/app_server/host/thread_host_ext_priv.h"

#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    const char* id;
    const char* name;
    const char* version;
    const char* category;
    const char* description;
    const char* author;
    const char* skill_name;
    const char* skill_md;
} th_builtin_plugin_t;

static const th_builtin_plugin_t k_builtin_plugins[] = {
    {"code-reviewer", "Code Reviewer", "1.0.0", "quality",
     "Structured diff and PR review checklist covering correctness, concurrency, security, and tests.",
     "pico-agent", "code-reviewer",
     "---\nname: code-reviewer\ndescription: Structured diff and PR code review checklist\n---\n\n"
     "# Code Reviewer\n\nReview changes systematically:\n"
     "1. Correctness & edge cases (null, empty, bounds, error paths).\n"
     "2. Concurrency & lifecycle (locks, cancellation, cleanup on error).\n"
     "3. Security boundaries (path traversal, injection, auth/trust, sandbox).\n"
     "4. Contract compatibility (RPC/API schemas, frontend types, migrations).\n"
     "5. Test coverage and concise, actionable findings with file/line refs.\n"},
    {"test-architect", "Test Architect", "1.0.0", "quality",
     "Design focused unit, E2E, and negative-path regression tests for code changes.",
     "pico-agent", "test-architect",
     "---\nname: test-architect\ndescription: Design unit, E2E, and negative-path tests\n---\n\n"
     "# Test Architect\n\nWhen designing tests:\n"
     "1. Cover the happy path, boundary values, and explicit rejection/error cases.\n"
     "2. Keep fixtures deterministic and isolated in temp directories.\n"
     "3. Verify cleanup, memory safety, and idempotency on repeated runs.\n"
     "4. Assert observable outputs and protocol contracts rather than internals.\n"},
    {"git-workflow", "Git Workflow", "1.0.0", "git",
     "Worktree isolation, atomic Conventional Commits, and clean pull request summaries.",
     "pico-agent", "git-workflow",
     "---\nname: git-workflow\ndescription: Worktree hygiene, atomic commits, and PR workflow\n---\n\n"
     "# Git Workflow\n\n1. Isolate parallel features or risky refactors in managed worktrees.\n"
     "2. Keep commits atomic and scoped with clear Conventional Commit titles.\n"
     "3. Inspect `git diff --staged` before committing; never stage secrets or build artifacts.\n"
     "4. Summarize why, key changes, and exact verification run in PR descriptions.\n"},
    {"security-auditor", "Security Auditor", "1.0.0", "quality",
     "Audit C, TypeScript, and Rust code for memory safety, injection, auth, and sandbox risks.",
     "pico-agent", "security-auditor",
     "---\nname: security-auditor\ndescription: Memory, injection, auth, and sandbox security audit\n---\n\n"
     "# Security Auditor\n\nCheck every boundary:\n"
     "1. Validate paths (realpath, symlink checks, traversal prevention).\n"
     "2. Avoid shell interpolation; use argv arrays and strict allowlists.\n"
     "3. Check auth/trust enforcement, least privilege, and secret redaction.\n"
     "4. Audit C memory ownership, integer overflow, bounds checks, and race conditions.\n"},
    {"docs-writer", "Docs Writer", "1.0.0", "docs",
     "Write concise, accurate README, architecture, and API docs grounded in the codebase.",
     "pico-agent", "docs-writer",
     "---\nname: docs-writer\ndescription: Concise README, architecture, and API documentation\n---\n\n"
     "# Docs Writer\n\n1. Ground every command, path, and API signature in real code.\n"
     "2. Lead with quick start and architecture overview before edge-case details.\n"
     "3. Keep sections scannable with tables and concrete examples.\n"
     "4. Update existing docs in place instead of creating redundant files.\n"},
    {"mcp-builder", "MCP Builder", "1.0.0", "mcp",
     "Scaffold, configure, and smoke-test local stdio or HTTP MCP servers.",
     "pico-agent", "mcp-builder",
     "---\nname: mcp-builder\ndescription: Scaffold and verify local stdio/HTTP MCP servers\n---\n\n"
     "# MCP Builder\n\n1. Define minimal, typed tool schemas with strict input validation.\n"
     "2. Keep stdio stdout strictly JSON-RPC; log diagnostics to stderr.\n"
     "3. Bound timeouts and payload sizes; return structured errors.\n"
     "4. Register in pico-agent MCP settings and verify connectivity with Test.\n"},
    {NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL},
};

static const th_builtin_plugin_t*
find_builtin(const char* id)
{
    if (!id) return NULL;
    for (int i = 0; k_builtin_plugins[i].id; i++) {
        if (strcmp(k_builtin_plugins[i].id, id) == 0) return &k_builtin_plugins[i];
    }
    return NULL;
}

static bool
str_contains_ci(const char* hay, const char* needle)
{
    if (!needle || !needle[0]) return true;
    if (!hay || !hay[0]) return false;
    size_t nlen = strlen(needle);
    for (const char* p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

static char*
read_file_capped(const char* path, size_t max_bytes)
{
    struct stat st;
    if (lstat(path, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) return NULL;
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    char* buf = (char*)malloc(max_bytes + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, max_bytes, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

static void
plugins_db_path(thread_host_t* h, char* out, size_t cap)
{
    snprintf(out, cap, "%.*s/plugins.json", (int)(cap - 14), h->desktop_dir);
}

static csilk_json_t*
load_plugins_db(thread_host_t* h)
{
    char fp[PATH_MAX];
    plugins_db_path(h, fp, sizeof(fp));
    char* raw = read_file_capped(fp, 262144);
    csilk_json_t* doc = raw ? csilk_json_parse(raw) : NULL;
    free(raw);
    if (!doc || !csilk_json_is_object(doc) || !csilk_json_is_array(csilk_json_get(doc, "installed"))) {
        csilk_json_free(doc);
        doc = csilk_json_object();
        csilk_json_add_int(doc, "version", 1);
        csilk_json_add_array(doc, "installed", csilk_json_array());
    }
    return doc;
}

static int
save_plugins_db(thread_host_t* h, const csilk_json_t* doc, char* err_buf, size_t err_cap)
{
    if (th_ensure_dir_0700(h->desktop_dir, err_buf, err_cap) != 0) return -1;
    char fp[PATH_MAX];
    plugins_db_path(h, fp, sizeof(fp));
    size_t len = 0;
    char* s = csilk_json_serialize(doc, &len);
    if (!s) {
        snprintf(err_buf, err_cap, "serialization failed");
        return -1;
    }
    int rc = th_write_file_atomic_0600(fp, s, len, err_buf, err_cap);
    free(s);
    return rc;
}

static csilk_json_t*
find_installed(const csilk_json_t* db, const char* id, size_t* out_idx)
{
    const csilk_json_t* arr = csilk_json_get_array(db, "installed");
    if (!arr) return NULL;
    size_t n = csilk_json_array_size(arr);
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* it = csilk_json_array_get(arr, i);
        const char* iid = it ? csilk_json_get_string(it, "id") : NULL;
        if (iid && strcmp(iid, id) == 0) {
            if (out_idx) *out_idx = i;
            return it;
        }
    }
    return NULL;
}

static csilk_json_t*
builtin_to_json(const th_builtin_plugin_t* b, const csilk_json_t* inst)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "id", b->id);
    csilk_json_add_string(o, "name", b->name);
    csilk_json_add_string(o, "version", b->version);
    csilk_json_add_string(o, "category", b->category);
    csilk_json_add_string(o, "description", b->description);
    csilk_json_add_string(o, "author", b->author);
    csilk_json_add_string(o, "source", "builtin");
    csilk_json_add_bool(o, "installed", inst != NULL);
    csilk_json_add_bool(o, "enabled", inst ? (csilk_json_get_bool(inst, "enabled") != 0) : false);
    if (inst) csilk_json_add_int(o, "installedAt", csilk_json_as_int64(csilk_json_get(inst, "installedAt"), 0));
    csilk_json_t* sk = csilk_json_array();
    csilk_json_array_append(sk, csilk_json_string_new(b->skill_name));
    csilk_json_add_array(o, "skills", sk);
    return o;
}

static void
sync_plugin_skills(thread_host_t* h, const csilk_json_t* entry, bool enable, char* err_buf, size_t err_cap)
{
    const char* pid = csilk_json_get_string(entry, "id");
    const csilk_json_t* skills = csilk_json_get_array(entry, "skills");
    char user_skills[PATH_MAX];
    snprintf(user_skills, sizeof(user_skills), "%.*s/skills", (int)(sizeof(user_skills) - 8), h->pico_home);
    if (!skills || !pid) return;
    size_t n = csilk_json_array_size(skills);
    for (size_t i = 0; i < n; i++) {
        const char* sname = csilk_json_string_value(csilk_json_array_get(skills, i));
        if (!th_is_safe_skill_name(sname)) continue;
        if (!enable) {
            (void)th_skill_remove_safe(user_skills, sname, err_buf, err_cap);
            continue;
        }
        const th_builtin_plugin_t* b = find_builtin(pid);
        if (b && strcmp(b->skill_name, sname) == 0) {
            (void)th_skill_write_atomic(user_skills, sname, b->skill_md, NULL, err_buf, err_cap);
        } else {
            char bak_md[PATH_MAX];
            if (snprintf(bak_md, sizeof(bak_md), "%s/plugins/%s/skills/%s/SKILL.md", h->pico_home, pid, sname) < (int)sizeof(bak_md)) {
                char* md = read_file_capped(bak_md, 32768);
                if (md) {
                    (void)th_skill_write_atomic(user_skills, sname, md, NULL, err_buf, err_cap);
                    free(md);
                }
            }
        }
    }
}

void
th_handle_plugins_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* query = params ? csilk_json_get_string(params, "query") : NULL;
    const char* cat = params ? csilk_json_get_string(params, "category") : NULL;
    if (cat && (strcmp(cat, "all") == 0 || !cat[0])) cat = NULL;

    csilk_json_t* db = load_plugins_db(h);
    csilk_json_t* out = csilk_json_array();
    for (int i = 0; k_builtin_plugins[i].id; i++) {
        const th_builtin_plugin_t* b = &k_builtin_plugins[i];
        if (cat && strcasecmp(b->category, cat) != 0) continue;
        if (query && query[0] && !str_contains_ci(b->id, query) && !str_contains_ci(b->name, query) &&
            !str_contains_ci(b->description, query) && !str_contains_ci(b->category, query)) continue;
        csilk_json_array_append(out, builtin_to_json(b, find_installed(db, b->id, NULL)));
    }
    const csilk_json_t* inst_arr = csilk_json_get_array(db, "installed");
    size_t n = inst_arr ? csilk_json_array_size(inst_arr) : 0;
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* it = csilk_json_array_get(inst_arr, i);
        const char* pid = it ? csilk_json_get_string(it, "id") : NULL;
        if (!pid || find_builtin(pid)) continue;
        const char* icat = csilk_json_get_string(it, "category");
        const char* iname = csilk_json_get_string(it, "name");
        const char* idesc = csilk_json_get_string(it, "description");
        if (cat && (!icat || strcasecmp(icat, cat) != 0)) continue;
        if (query && query[0] && !str_contains_ci(pid, query) && !str_contains_ci(iname, query) &&
            !str_contains_ci(idesc, query) && !str_contains_ci(icat, query)) continue;
        csilk_json_t* cp = csilk_json_copy(it);
        if (cp) {
            csilk_json_add_bool(cp, "installed", true);
            csilk_json_array_append(out, cp);
        }
    }
    csilk_json_free(db);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "plugins", out);
    th_send_result(h, id_node, res);
}

static csilk_json_t*
install_local_plugin(thread_host_t* h, const char* src_raw, char* err_buf, size_t err_cap)
{
    char src_real[PATH_MAX];
    if (!realpath(src_raw, src_real)) {
        snprintf(err_buf, err_cap, "sourcePath does not exist");
        return NULL;
    }
    char mpath[PATH_MAX];
    if (snprintf(mpath, sizeof(mpath), "%s/plugin.json", src_real) >= (int)sizeof(mpath)) {
        snprintf(err_buf, err_cap, "manifest path too long");
        return NULL;
    }
    char* raw = read_file_capped(mpath, 65536);
    if (!raw) {
        snprintf(err_buf, err_cap, "plugin.json not found or unreadable");
        return NULL;
    }
    csilk_json_t* man = csilk_json_parse(raw);
    free(raw);
    const char* pid = man ? csilk_json_get_string(man, "id") : NULL;
    const char* pname = man ? csilk_json_get_string(man, "name") : NULL;
    if (!th_is_safe_skill_name(pid) || !pname || !pname[0]) {
        csilk_json_free(man);
        snprintf(err_buf, err_cap, "plugin.json requires valid id and name");
        return NULL;
    }
    char pdir[PATH_MAX];
    char bak_man[PATH_MAX];
    if (snprintf(pdir, sizeof(pdir), "%s/plugins/%s", h->pico_home, pid) >= (int)sizeof(pdir) ||
        th_ensure_dir_0700(pdir, err_buf, err_cap) != 0) {
        csilk_json_free(man);
        return NULL;
    }
    if (snprintf(bak_man, sizeof(bak_man), "%s/plugin.json", pdir) < (int)sizeof(bak_man)) {
        size_t ml = 0;
        char* ms = csilk_json_serialize(man, &ml);
        if (ms) { (void)th_write_file_atomic_0600(bak_man, ms, ml, err_buf, err_cap); free(ms); }
    }
    csilk_json_t* skills_arr = csilk_json_array();
    char sroot[PATH_MAX];
    if (snprintf(sroot, sizeof(sroot), "%s/skills", src_real) < (int)sizeof(sroot)) {
        DIR* dir = opendir(sroot);
        if (dir) {
            struct dirent* ent;
            char bak_sroot[PATH_MAX];
            snprintf(bak_sroot, sizeof(bak_sroot), "%.*s/skills", (int)(sizeof(bak_sroot) - 8), pdir);
            while ((ent = readdir(dir)) != NULL) {
                if (!th_is_safe_skill_name(ent->d_name)) continue;
                char smd[PATH_MAX];
                if (snprintf(smd, sizeof(smd), "%s/%s/SKILL.md", sroot, ent->d_name) >= (int)sizeof(smd)) continue;
                char* md = read_file_capped(smd, 32768);
                if (!md) continue;
                if (th_skill_write_atomic(bak_sroot, ent->d_name, md, NULL, err_buf, err_cap) == 0) {
                    csilk_json_array_append(skills_arr, csilk_json_string_new(ent->d_name));
                }
                free(md);
            }
            closedir(dir);
        }
    }
    csilk_json_t* entry = csilk_json_object();
    csilk_json_add_string(entry, "id", pid);
    csilk_json_add_string(entry, "name", pname);
    csilk_json_add_string(entry, "version", csilk_json_get_string(man, "version") ? csilk_json_get_string(man, "version") : "1.0.0");
    csilk_json_add_string(entry, "category", csilk_json_get_string(man, "category") ? csilk_json_get_string(man, "category") : "workflow");
    csilk_json_add_string(entry, "description", csilk_json_get_string(man, "description") ? csilk_json_get_string(man, "description") : "");
    csilk_json_add_string(entry, "author", csilk_json_get_string(man, "author") ? csilk_json_get_string(man, "author") : "local");
    csilk_json_add_string(entry, "source", "local");
    csilk_json_add_string(entry, "sourcePath", src_real);
    csilk_json_add_bool(entry, "enabled", true);
    csilk_json_add_int(entry, "installedAt", (int64_t)time(NULL));
    csilk_json_add_array(entry, "skills", skills_arr);
    csilk_json_free(man);
    return entry;
}

static csilk_json_t*
replace_or_append_installed(csilk_json_t* db, csilk_json_t* entry)
{
    const char* pid = csilk_json_get_string(entry, "id");
    csilk_json_t* next = csilk_json_object();
    csilk_json_add_int(next, "version", 1);
    csilk_json_t* arr = csilk_json_array();
    const csilk_json_t* old = csilk_json_get_array(db, "installed");
    size_t n = old ? csilk_json_array_size(old) : 0;
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* it = csilk_json_array_get(old, i);
        const char* iid = it ? csilk_json_get_string(it, "id") : NULL;
        if (iid && strcmp(iid, pid) == 0) continue;
        csilk_json_t* cp = csilk_json_copy(it);
        if (cp) csilk_json_array_append(arr, cp);
    }
    csilk_json_array_append(arr, csilk_json_copy(entry));
    csilk_json_add_array(next, "installed", arr);
    return next;
}

void
th_handle_plugins_install(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* src_path = params ? csilk_json_get_string(params, "sourcePath") : NULL;
    const char* pid = params ? csilk_json_get_string(params, "id") : NULL;
    char err[256] = {0};
    csilk_json_t* entry = NULL;

    if (src_path && src_path[0]) {
        entry = install_local_plugin(h, src_path, err, sizeof(err));
        if (!entry) { th_send_error(h, id_node, -32602, err[0] ? err : "failed to install local plugin"); return; }
    } else if (pid && pid[0]) {
        const th_builtin_plugin_t* b = find_builtin(pid);
        if (!b) { th_send_error(h, id_node, -32004, "plugin not found in catalog"); return; }
        entry = csilk_json_object();
        csilk_json_add_string(entry, "id", b->id);
        csilk_json_add_string(entry, "name", b->name);
        csilk_json_add_string(entry, "version", b->version);
        csilk_json_add_string(entry, "category", b->category);
        csilk_json_add_string(entry, "description", b->description);
        csilk_json_add_string(entry, "author", b->author);
        csilk_json_add_string(entry, "source", "builtin");
        csilk_json_add_bool(entry, "enabled", true);
        csilk_json_add_int(entry, "installedAt", (int64_t)time(NULL));
        csilk_json_t* sk = csilk_json_array();
        csilk_json_array_append(sk, csilk_json_string_new(b->skill_name));
        csilk_json_add_array(entry, "skills", sk);
    } else {
        th_send_error(h, id_node, -32602, "id or sourcePath is required");
        return;
    }

    sync_plugin_skills(h, entry, true, err, sizeof(err));
    csilk_json_t* db = load_plugins_db(h);
    csilk_json_t* next = replace_or_append_installed(db, entry);
    csilk_json_free(db);
    if (save_plugins_db(h, next, err, sizeof(err)) != 0) {
        csilk_json_free(next);
        csilk_json_free(entry);
        th_send_error(h, id_node, -32000, err[0] ? err : "failed to save plugins");
        return;
    }
    csilk_json_free(next);
    csilk_json_add_bool(entry, "installed", true);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_object(res, "plugin", entry);
    th_send_result(h, id_node, res);
}

void
th_handle_plugins_toggle(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* pid = params ? csilk_json_get_string(params, "id") : NULL;
    if (!pid || !pid[0] || !params || !csilk_json_get(params, "enabled")) {
        th_send_error(h, id_node, -32602, "id and enabled are required");
        return;
    }
    bool enabled = csilk_json_get_bool(params, "enabled") != 0;
    csilk_json_t* db = load_plugins_db(h);
    csilk_json_t* inst = find_installed(db, pid, NULL);
    if (!inst) { csilk_json_free(db); th_send_error(h, id_node, -32004, "plugin is not installed"); return; }

    char err[256] = {0};
    csilk_json_t* updated = csilk_json_object();
    size_t un = csilk_json_object_size(inst);
    for (size_t i = 0; i < un; i++) {
        const char* k = csilk_json_object_key(inst, i);
        const csilk_json_t* v = csilk_json_object_val(inst, i);
        if (!k || !v || strcmp(k, "enabled") == 0) continue;
        csilk_json_t* cp = csilk_json_copy(v);
        if (cp) csilk_json_add_object(updated, k, cp);
    }
    csilk_json_add_bool(updated, "enabled", enabled);
    sync_plugin_skills(h, updated, enabled, err, sizeof(err));
    csilk_json_t* next = replace_or_append_installed(db, updated);
    csilk_json_free(db);
    if (save_plugins_db(h, next, err, sizeof(err)) != 0) {
        csilk_json_free(next);
        csilk_json_free(updated);
        th_send_error(h, id_node, -32000, err);
        return;
    }
    csilk_json_free(next);
    csilk_json_add_bool(updated, "installed", true);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_object(res, "plugin", updated);
    th_send_result(h, id_node, res);
}

void
th_handle_plugins_uninstall(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* pid = params ? csilk_json_get_string(params, "id") : NULL;
    if (!pid || !pid[0]) { th_send_error(h, id_node, -32602, "id is required"); return; }
    csilk_json_t* db = load_plugins_db(h);
    csilk_json_t* inst = find_installed(db, pid, NULL);
    if (!inst) { csilk_json_free(db); th_send_error(h, id_node, -32004, "plugin is not installed"); return; }

    char err[256] = {0};
    sync_plugin_skills(h, inst, false, err, sizeof(err));
    const csilk_json_t* skills = csilk_json_get_array(inst, "skills");
    if (th_is_safe_skill_name(pid) && strcmp(csilk_json_get_string(inst, "source") ? csilk_json_get_string(inst, "source") : "", "local") == 0) {
        char bak_sroot[PATH_MAX], pdir[PATH_MAX], bak_man[PATH_MAX];
        snprintf(pdir, sizeof(pdir), "%.*s/plugins/%s", (int)(sizeof(pdir) - 80), h->pico_home, pid);
        snprintf(bak_sroot, sizeof(bak_sroot), "%.*s/skills", (int)(sizeof(bak_sroot) - 8), pdir);
        if (skills) {
            for (size_t i = 0; i < csilk_json_array_size(skills); i++) {
                (void)th_skill_remove_safe(bak_sroot, csilk_json_string_value(csilk_json_array_get(skills, i)), err, sizeof(err));
            }
        }
        (void)rmdir(bak_sroot);
        snprintf(bak_man, sizeof(bak_man), "%.*s/plugin.json", (int)(sizeof(bak_man) - 14), pdir);
        (void)unlink(bak_man);
        (void)rmdir(pdir);
    }

    csilk_json_t* next = csilk_json_object();
    csilk_json_add_int(next, "version", 1);
    csilk_json_t* arr = csilk_json_array();
    const csilk_json_t* old = csilk_json_get_array(db, "installed");
    for (size_t i = 0; old && i < csilk_json_array_size(old); i++) {
        const csilk_json_t* it = csilk_json_array_get(old, i);
        const char* iid = it ? csilk_json_get_string(it, "id") : NULL;
        if (iid && strcmp(iid, pid) == 0) continue;
        csilk_json_array_append(arr, csilk_json_copy(it));
    }
    csilk_json_add_array(next, "installed", arr);
    csilk_json_free(db);
    (void)save_plugins_db(h, next, err, sizeof(err));
    csilk_json_free(next);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

#include "services/ai/coding/lsp/coding_lsp_priv.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static bool
find_executable_on_path(const char* name, char* out, size_t cap)
{
    if (!name || !name[0]) return false;
    if (strchr(name, '/') != NULL) {
        if (access(name, X_OK) == 0) {
            if (out && cap) snprintf(out, cap, "%s", name);
            return true;
        }
        return false;
    }
    const char* path = getenv("PATH");
    if (!path || !path[0]) path = "/usr/local/bin:/usr/bin:/bin";
    char copy[4096];
    snprintf(copy, sizeof(copy), "%s", path);
    char* sp = NULL;
    for (char* tok = strtok_r(copy, ":", &sp); tok; tok = strtok_r(NULL, ":", &sp)) {
        char cand[PATH_MAX];
        int n = snprintf(cand, sizeof(cand), "%s/%s", tok, name);
        if (n > 0 && n < (int)sizeof(cand) && access(cand, X_OK) == 0) {
            if (out && cap) snprintf(out, cap, "%s", cand);
            return true;
        }
    }
    return false;
}

static bool
file_exists(const char* path)
{
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static const char*
file_ext(const char* path)
{
    if (!path) return "";
    const char* slash = strrchr(path, '/');
    const char* base = slash ? slash + 1 : path;
    const char* dot = strrchr(base, '.');
    return dot ? dot : "";
}

bool
coding_lsp_lang_for_path(const char* path, char* out_lang, size_t lang_cap,
                         char* out_key, size_t key_cap)
{
    static const struct {
        const char* ext;
        const char* lang;
        const char* key;
    } k_map[] = {
        {".c", "c", "clangd"},
        {".h", "c", "clangd"},
        {".cc", "cpp", "clangd"},
        {".cpp", "cpp", "clangd"},
        {".cxx", "cpp", "clangd"},
        {".hh", "cpp", "clangd"},
        {".hpp", "cpp", "clangd"},
        {".hxx", "cpp", "clangd"},
        {".ts", "typescript", "ts"},
        {".tsx", "typescriptreact", "ts"},
        {".mts", "typescript", "ts"},
        {".cts", "typescript", "ts"},
        {".js", "javascript", "ts"},
        {".jsx", "javascriptreact", "ts"},
        {".mjs", "javascript", "ts"},
        {".cjs", "javascript", "ts"},
        {".rs", "rust", "rust"},
        {".go", "go", "go"},
        {".py", "python", "python"},
        {".pyi", "python", "python"},
    };
    const char* ext = file_ext(path);
    if (!ext[0]) return false;
    for (size_t i = 0; i < sizeof(k_map) / sizeof(k_map[0]); i++) {
        if (strcasecmp(ext, k_map[i].ext) == 0) {
            if (out_lang && lang_cap) snprintf(out_lang, lang_cap, "%s", k_map[i].lang);
            if (out_key && key_cap) snprintf(out_key, key_cap, "%s", k_map[i].key);
            return true;
        }
    }
    return false;
}

bool
coding_lsp_server_key_for_lang(const char* lang, char* out_lang, size_t lang_cap,
                               char* out_key, size_t key_cap)
{
    if (!lang || !lang[0]) return false;
    static const struct {
        const char* alias;
        const char* lang;
        const char* key;
    } k_map[] = {
        {"c", "c", "clangd"},
        {"clangd", "c", "clangd"},
        {"cpp", "cpp", "clangd"},
        {"c++", "cpp", "clangd"},
        {"ts", "typescript", "ts"},
        {"typescript", "typescript", "ts"},
        {"typescriptreact", "typescriptreact", "ts"},
        {"js", "javascript", "ts"},
        {"javascript", "javascript", "ts"},
        {"javascriptreact", "javascriptreact", "ts"},
        {"rs", "rust", "rust"},
        {"rust", "rust", "rust"},
        {"go", "go", "go"},
        {"golang", "go", "go"},
        {"py", "python", "python"},
        {"python", "python", "python"},
    };
    for (size_t i = 0; i < sizeof(k_map) / sizeof(k_map[0]); i++) {
        if (strcasecmp(lang, k_map[i].alias) == 0) {
            if (out_lang && lang_cap) snprintf(out_lang, lang_cap, "%s", k_map[i].lang);
            if (out_key && key_cap) snprintf(out_key, key_cap, "%s", k_map[i].key);
            return true;
        }
    }
    if (out_lang && lang_cap) snprintf(out_lang, lang_cap, "%s", lang);
    if (out_key && key_cap) snprintf(out_key, key_cap, "%s", lang);
    return true;
}

static bool
probe_compile_commands_dir(const char* ws_root, char* out_dir, size_t cap)
{
    if (!ws_root || !ws_root[0]) return false;
    char cand[PATH_MAX];
    if (snprintf(cand, sizeof(cand), "%s/compile_commands.json", ws_root) < (int)sizeof(cand) &&
        file_exists(cand)) {
        snprintf(out_dir, cap, "%s", ws_root);
        return true;
    }
    if (snprintf(cand, sizeof(cand), "%s/build/compile_commands.json", ws_root) < (int)sizeof(cand) &&
        file_exists(cand)) {
        snprintf(out_dir, cap, "%s/build", ws_root);
        return true;
    }
    return false;
}

static bool
file_contains_str(const char* path, const char* needle)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) return false;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

static bool
path_within_dir(const char* base, const char* path)
{
    size_t blen = strlen(base);
    if (blen == 1 && base[0] == '/') return path[0] == '/';
    while (blen > 1 && base[blen - 1] == '/') blen--;
    return strncmp(path, base, blen) == 0 && (path[blen] == '/' || path[blen] == '\0');
}

void
coding_lsp_effective_root(const char* ws_real, const char* resolved_path,
                          const char* server_key, char* out_root, size_t out_cap)
{
    if (!out_root || out_cap == 0) return;
    snprintf(out_root, out_cap, "%s", (ws_real && ws_real[0]) ? ws_real : ".");
    if (!ws_real || !ws_real[0] || !resolved_path || !resolved_path[0] || !server_key) return;
    bool is_rust = (strcmp(server_key, "rust") == 0);
    bool is_go = (strcmp(server_key, "go") == 0);
    if (!is_rust && !is_go) return;
    if (!path_within_dir(ws_real, resolved_path)) return;

    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", resolved_path);
    char* slash = strrchr(dir, '/');
    if (!slash) return;
    if (slash == dir) slash[1] = '\0';
    else *slash = '\0';

    char nearest[PATH_MAX] = {0};
    char highest_ws[PATH_MAX] = {0};
    for (;;) {
        if (!path_within_dir(ws_real, dir)) break;
        char marker[PATH_MAX + 32];
        if (is_rust) {
            if (snprintf(marker, sizeof(marker), "%s/Cargo.toml", dir) < (int)sizeof(marker) &&
                file_exists(marker)) {
                if (!nearest[0]) snprintf(nearest, sizeof(nearest), "%s", dir);
                if (file_contains_str(marker, "[workspace]")) {
                    snprintf(highest_ws, sizeof(highest_ws), "%s", dir);
                }
            }
        } else {
            if (snprintf(marker, sizeof(marker), "%s/go.work", dir) < (int)sizeof(marker) &&
                file_exists(marker)) {
                snprintf(highest_ws, sizeof(highest_ws), "%s", dir);
            }
            if (!nearest[0] &&
                snprintf(marker, sizeof(marker), "%s/go.mod", dir) < (int)sizeof(marker) &&
                file_exists(marker)) {
                snprintf(nearest, sizeof(nearest), "%s", dir);
            }
        }
        if (strcmp(dir, ws_real) == 0 || strcmp(dir, "/") == 0) break;
        char* p = strrchr(dir, '/');
        if (!p) break;
        if (p == dir) p[1] = '\0';
        else *p = '\0';
    }
    if (highest_ws[0]) snprintf(out_root, out_cap, "%s", highest_ws);
    else if (nearest[0]) snprintf(out_root, out_cap, "%s", nearest);
}

static bool
is_rustup_shim(const char* exe)
{
    if (strstr(exe, "/rustup/") != NULL) return true;
    char link[PATH_MAX];
    ssize_t n = readlink(exe, link, sizeof(link) - 1);
    if (n <= 0) return false;
    link[n] = '\0';
    if (strcmp(link, "rustup") == 0) return true;
    return n >= 7 && strcmp(link + n - 7, "/rustup") == 0;
}

static bool
probe_exe_version_ok(const char* exe)
{
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            dup2(dn, STDOUT_FILENO);
            dup2(dn, STDERR_FILENO);
            if (dn > STDERR_FILENO) close(dn);
        }
        char* const argv[] = {(char*)exe, "--version", NULL};
        execv(exe, argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool
resolve_builtin_server(const char* ws_root, const char* server_key,
                       coding_lsp_resolved_server_t* out, char* reason, size_t reason_cap)
{
    char exe[PATH_MAX];
    if (strcmp(server_key, "clangd") == 0) {
        if (!find_executable_on_path("clangd", exe, sizeof(exe))) {
            if (reason && reason_cap) snprintf(reason, reason_cap, "clangd not found on PATH");
            return false;
        }
        snprintf(out->command, sizeof(out->command), "%s", exe);
        snprintf(out->args[out->arg_count++], sizeof(out->args[0]), "--background-index");
        snprintf(out->args[out->arg_count++], sizeof(out->args[0]), "--log=error");
        char cc_dir[PATH_MAX];
        if (probe_compile_commands_dir(ws_root, cc_dir, sizeof(cc_dir))) {
            snprintf(out->args[out->arg_count++], sizeof(out->args[0]),
                     "--compile-commands-dir=%.4000s", cc_dir);
        }
        out->is_builtin = true;
        out->found = true;
        return true;
    }
    if (strcmp(server_key, "ts") == 0) {
        if (find_executable_on_path("vtsls", exe, sizeof(exe)) ||
            find_executable_on_path("typescript-language-server", exe, sizeof(exe))) {
            snprintf(out->command, sizeof(out->command), "%s", exe);
            snprintf(out->args[out->arg_count++], sizeof(out->args[0]), "--stdio");
            out->is_builtin = true;
            out->found = true;
            return true;
        }
        if (reason && reason_cap) snprintf(reason, reason_cap, "vtsls/typescript-language-server not found on PATH");
        return false;
    }
    if (strcmp(server_key, "rust") == 0) {
        if (!find_executable_on_path("rust-analyzer", exe, sizeof(exe))) {
            if (reason && reason_cap) snprintf(reason, reason_cap, "rust-analyzer not found on PATH");
            return false;
        }
        if (is_rustup_shim(exe) && !probe_exe_version_ok(exe)) {
            if (reason && reason_cap) snprintf(reason, reason_cap, "rust-analyzer rustup component not installed");
            return false;
        }
        snprintf(out->command, sizeof(out->command), "%s", exe);
        out->is_builtin = true;
        out->found = true;
        return true;
    }
    if (strcmp(server_key, "go") == 0) {
        if (!find_executable_on_path("gopls", exe, sizeof(exe))) {
            if (reason && reason_cap) snprintf(reason, reason_cap, "gopls not found on PATH");
            return false;
        }
        snprintf(out->command, sizeof(out->command), "%s", exe);
        out->is_builtin = true;
        out->found = true;
        return true;
    }
    if (strcmp(server_key, "python") == 0) {
        if (find_executable_on_path("basedpyright-langserver", exe, sizeof(exe)) ||
            find_executable_on_path("pyright-langserver", exe, sizeof(exe))) {
            snprintf(out->command, sizeof(out->command), "%s", exe);
            snprintf(out->args[out->arg_count++], sizeof(out->args[0]), "--stdio");
            out->is_builtin = true;
            out->found = true;
            return true;
        }
        if (find_executable_on_path("pylsp", exe, sizeof(exe))) {
            snprintf(out->command, sizeof(out->command), "%s", exe);
            out->is_builtin = true;
            out->found = true;
            return true;
        }
        if (reason && reason_cap) snprintf(reason, reason_cap, "basedpyright/pyright/pylsp not found on PATH");
        return false;
    }
    if (reason && reason_cap) snprintf(reason, reason_cap, "no builtin LSP server for '%s'", server_key);
    return false;
}

int
coding_lsp_resolve_server(const char* workspace_root, const char* lang_id, const char* server_key,
                          const coding_lsp_runtime_cfg_t* cfg, coding_lsp_resolved_server_t* out,
                          char* reason, size_t reason_cap)
{
    memset(out, 0, sizeof(*out));
    snprintf(out->language_id, sizeof(out->language_id), "%s", lang_id ? lang_id : "");
    snprintf(out->server_key, sizeof(out->server_key), "%s", server_key ? server_key : "");

    if (cfg) {
        for (size_t i = 0; i < cfg->server_count; i++) {
            const coding_lsp_server_override_t* ov = &cfg->servers[i];
            if (strcasecmp(ov->language, lang_id) != 0 && strcasecmp(ov->language, server_key) != 0) {
                continue;
            }
            if (ov->has_enabled && !ov->enabled) {
                out->disabled = true;
                if (reason && reason_cap) snprintf(reason, reason_cap, "lsp server '%s' disabled by config", ov->language);
                return -1;
            }
            if (ov->command[0]) {
                if (!cfg->allow_custom_commands) {
                    if (reason && reason_cap) {
                        snprintf(reason, reason_cap, "custom lsp command blocked in untrusted workspace");
                    }
                    return -1;
                }
                char exe[PATH_MAX];
                if (!find_executable_on_path(ov->command, exe, sizeof(exe))) {
                    if (reason && reason_cap) snprintf(reason, reason_cap, "lsp command not found: %s", ov->command);
                    return -1;
                }
                snprintf(out->command, sizeof(out->command), "%s", exe);
                for (size_t a = 0; a < ov->arg_count && out->arg_count < 16; a++) {
                    snprintf(out->args[out->arg_count++], sizeof(out->args[0]), "%s", ov->args[a]);
                }
                out->is_builtin = false;
                out->found = true;
                return 0;
            }
        }
    }
    return resolve_builtin_server(workspace_root, server_key, out, reason, reason_cap) ? 0 : -1;
}

static bool
ws_has_c_project(const char* ws_root)
{
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/CMakeLists.txt", ws_root);
    if (file_exists(p)) return true;
    snprintf(p, sizeof(p), "%s/Makefile", ws_root);
    if (file_exists(p)) return true;
    snprintf(p, sizeof(p), "%s/meson.build", ws_root);
    if (file_exists(p)) return true;
    return false;
}

csilk_json_t*
coding_lsp_detect_workspace(const char* workspace_root)
{
    coding_lsp_runtime_cfg_t cfg;
    coding_lsp_get_runtime_config(&cfg);

    const char* ws = (workspace_root && workspace_root[0]) ? workspace_root : ".";
    char cc_dir[PATH_MAX] = {0};
    bool has_cc = probe_compile_commands_dir(ws, cc_dir, sizeof(cc_dir));
    bool has_c_markers = ws_has_c_project(ws);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "enabled", cfg.enabled);
    csilk_json_add_bool(res, "auto_diagnostics_on_patch", cfg.auto_diagnostics_on_patch);
    csilk_json_add_bool(res, "sandbox_enabled", cfg.sandbox_enabled);
    csilk_json_add_bool(res, "compile_commands_found", has_cc);
    if (has_cc) csilk_json_add_string(res, "compile_commands_dir", cc_dir);
    csilk_json_add_bool(res, "c_project_detected", has_c_markers);
    if (has_c_markers && !has_cc) {
        csilk_json_add_string(res, "hint", "Generate compile_commands.json for accurate clangd indexing");
    }

    static const char* const k_keys[] = {"clangd", "ts", "rust", "go", "python"};
    csilk_json_t* servers = csilk_json_array();
    for (size_t i = 0; i < sizeof(k_keys) / sizeof(k_keys[0]); i++) {
        coding_lsp_resolved_server_t spec;
        char reason[128] = {0};
        int rc = coding_lsp_resolve_server(ws, k_keys[i], k_keys[i], &cfg, &spec, reason, sizeof(reason));
        csilk_json_t* s = csilk_json_object();
        csilk_json_add_string(s, "language", k_keys[i]);
        csilk_json_add_bool(s, "available", rc == 0);
        if (rc == 0) {
            csilk_json_add_string(s, "command", spec.command);
            csilk_json_add_bool(s, "builtin", spec.is_builtin);
        } else {
            csilk_json_add_string(s, "reason", reason);
        }
        csilk_json_array_append(servers, s);
    }
    csilk_json_add_array(res, "servers", servers);
    return res;
}

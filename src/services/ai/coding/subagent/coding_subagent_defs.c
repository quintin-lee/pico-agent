#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/subagent/coding_subagent_defs_priv.h"
#include "services/ai/coding/subagent/coding_subagent_shared.h"
#include "cli/config/coding_config.h"

#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* Built-in & Custom Agent Definition Discovery                               */
/* -------------------------------------------------------------------------- */

static void
init_builtin_defs(coding_subagent_def_t* builtins, size_t* out_count)
{
    size_t n = 0;

    memset(&builtins[n], 0, sizeof(builtins[n]));
    snprintf(builtins[n].name, sizeof(builtins[n].name), "default");
    snprintf(builtins[n].description,
             sizeof(builtins[n].description),
             "General sub-task agent (read-only default)");
    snprintf(builtins[n].when_to_use,
             sizeof(builtins[n].when_to_use),
             "Self-contained tasks not matching a specialist.");
    builtins[n].auto_invoke = true;
    builtins[n].mode = AI_SANDBOX_READ_ONLY;
    builtins[n].has_mode = true;
    builtins[n].max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    snprintf(builtins[n].system_prompt,
             sizeof(builtins[n].system_prompt),
             "Delegated sub-task:");
    snprintf(builtins[n].source, sizeof(builtins[n].source), "builtin");
    n++;

    memset(&builtins[n], 0, sizeof(builtins[n]));
    snprintf(builtins[n].name, sizeof(builtins[n].name), "explorer");
    snprintf(builtins[n].description,
             sizeof(builtins[n].description),
             "Read-only codebase researcher");
    snprintf(builtins[n].when_to_use,
             sizeof(builtins[n].when_to_use),
             "Broad exploration, architecture maps, call chains.");
    snprintf(builtins[n].triggers,
             sizeof(builtins[n].triggers),
             "architecture,codebase,how does,trace,call chain,call path,walk through,map out,overview,explore,survey,find all,across the repo,across the codebase,where is,investigate,root cause,diagnose,source code,analyze project,project structure,entire repo,cross-module,how it works");
    builtins[n].auto_invoke = true;
    builtins[n].mode = AI_SANDBOX_READ_ONLY;
    builtins[n].has_mode = true;
    builtins[n].max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    snprintf(builtins[n].reasoning_effort, sizeof(builtins[n].reasoning_effort), "low");
    snprintf(builtins[n].tools,
             sizeof(builtins[n].tools),
             "read_file,list_dir,find_files,search_files,file_outline,lsp_query,view_image,list_mcp_resources,list_mcp_resource_templates,read_mcp_resource");
    snprintf(builtins[n].system_prompt,
             sizeof(builtins[n].system_prompt),
             "Explorer subagent (read-only): map files, symbols, call paths, and line numbers; proactively use `lsp_query` for symbols/definition/references/call_hierarchy before grep. Do not edit.");
    snprintf(builtins[n].source, sizeof(builtins[n].source), "builtin");
    n++;

    memset(&builtins[n], 0, sizeof(builtins[n]));
    snprintf(builtins[n].name, sizeof(builtins[n].name), "reviewer");
    snprintf(builtins[n].description,
             sizeof(builtins[n].description),
             "Read-only code/diff reviewer");
    snprintf(builtins[n].when_to_use,
             sizeof(builtins[n].when_to_use),
             "Bug/security audits, PR/diff and regression checks.");
    snprintf(builtins[n].triggers,
             sizeof(builtins[n].triggers),
             "code review,review,audit,security,vulnerability,regression,inspect diff,git diff,pull request,check bugs,find bugs,memory leak,race condition,deadlock,edge case,security check,security vulnerability,inspect,double-check,hidden risk");
    builtins[n].auto_invoke = true;
    builtins[n].mode = AI_SANDBOX_READ_ONLY;
    builtins[n].has_mode = true;
    builtins[n].max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    snprintf(builtins[n].tools,
             sizeof(builtins[n].tools),
             "read_file,list_dir,find_files,search_files,file_outline,lsp_query,shell_exec,shell_command,exec_command,write_stdin,run_checks,report_finding,list_mcp_resources,list_mcp_resource_templates,read_mcp_resource");
    snprintf(builtins[n].system_prompt,
             sizeof(builtins[n].system_prompt),
             "Reviewer (read-only): find bugs, security risks, edge cases, regressions; use `lsp_query` (references/call_hierarchy/diagnostics) before grep. Report each distinct real issue via `report_finding` once (title, body/evidence, priority P0-P3, confidence 0..1, file_path, line_start/line_end, suggestion, optional suggested_code without Markdown fences), then summarize by severity with file:line.");
    snprintf(builtins[n].source, sizeof(builtins[n].source), "builtin");
    n++;

    memset(&builtins[n], 0, sizeof(builtins[n]));
    snprintf(builtins[n].name, sizeof(builtins[n].name), "worker");
    snprintf(builtins[n].description,
             sizeof(builtins[n].description),
             "Bounded implementation agent");
    snprintf(builtins[n].when_to_use,
             sizeof(builtins[n].when_to_use),
             "Multi-file edits/refactors/tests (requires workspace-write + approval never).");
    snprintf(builtins[n].triggers,
             sizeof(builtins[n].triggers),
             "refactor,migrate,batch edit,parallel fix,parallel implement,multi-file,add unit tests,write tests,add tests");
    builtins[n].auto_invoke = true;
    builtins[n].mode = AI_SANDBOX_WORKSPACE_WRITE;
    builtins[n].has_mode = true;
    builtins[n].max_turns = 12;
    snprintf(builtins[n].system_prompt,
             sizeof(builtins[n].system_prompt),
             "Worker: complete the bounded edit cleanly, run relevant checks, report changed files and exact results.");
    snprintf(builtins[n].source, sizeof(builtins[n].source), "builtin");
    n++;

    *out_count = n;
}

static bool
def_exists(const coding_subagent_def_t* arr, size_t count, const char* name)
{
    for (size_t i = 0; i < count; i++) {
        if (strcasecmp(arr[i].name, name) == 0) {
            return true;
        }
    }
    return false;
}

static bool
is_agents_scalar_key(const char* k)
{
    if (!k) {
        return true;
    }
    return strcmp(k, "max_threads") == 0 ||
           strcmp(k, "max_concurrent") == 0 ||
           strcmp(k, "max_depth") == 0 ||
           strcmp(k, "default_max_turns") == 0 ||
           strcmp(k, "auto_mode") == 0 ||
           strcmp(k, "job_max_runtime_seconds") == 0;
}

static csilk_json_t*
read_json_file_for_agents(const char* path)
{
    FILE* f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 256 * 1024) {
        fclose(f);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    char*  buf = (char*)malloc(sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t rd = fread(buf, 1, sz, f);
    fclose(f);
    buf[rd] = '\0';
    csilk_json_t* doc = csilk_json_parse(buf);
    free(buf);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return NULL;
    }
    return doc;
}

static void
scan_agents_from_config_file(const char*            cfg_path,
                             bool                   is_toml,
                             const char*            source,
                             bool                   workspace_restricted,
                             coding_subagent_def_t* out,
                             size_t*                count,
                             size_t                 max_items)
{
    if (!cfg_path || !cfg_path[0] || *count >= max_items || access(cfg_path, R_OK) != 0) {
        return;
    }
    csilk_json_t* doc = is_toml ? pico_coding_toml_parse_file(cfg_path)
                                : read_json_file_for_agents(cfg_path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return;
    }
    const csilk_json_t* agents = csilk_json_get_object(doc, "agents");
    if (!agents || !csilk_json_is_object(agents)) {
        csilk_json_free(doc);
        return;
    }
    char cfg_dir[PATH_MAX] = {0};
    snprintf(cfg_dir, sizeof(cfg_dir), "%s", cfg_path);
    char* sl = strrchr(cfg_dir, '/');
    if (sl) {
        *sl = '\0';
    } else {
        snprintf(cfg_dir, sizeof(cfg_dir), ".");
    }

    size_t n = csilk_json_object_size(agents);
    for (size_t i = 0; i < n && *count < max_items; i++) {
        const char*         role_key = csilk_json_object_key(agents, i);
        const csilk_json_t* role_val = csilk_json_object_val(agents, i);
        if (!role_key || is_agents_scalar_key(role_key) || !role_val ||
            !csilk_json_is_object(role_val)) {
            continue;
        }
        coding_subagent_def_t def;
        bool                  ok = false;
        const char*           cfg_file = csilk_json_get_string(role_val, "config_file");
        if (cfg_file && cfg_file[0]) {
            if (strstr(cfg_file, "..") != NULL) {
                continue;
            }
            char resolved_file[PATH_MAX];
            if (cfg_file[0] == '/') {
                if (workspace_restricted) {
                    continue;
                }
                if (snprintf(resolved_file, sizeof(resolved_file), "%s", cfg_file) >=
                    (int)sizeof(resolved_file)) {
                    continue;
                }
            } else {
                if (snprintf(resolved_file, sizeof(resolved_file), "%s/%s", cfg_dir, cfg_file) >=
                    (int)sizeof(resolved_file)) {
                    continue;
                }
            }
            if (coding_subagent_defs_priv_parse_toml_file(
                    resolved_file, source, workspace_restricted, &def)) {
                snprintf(def.name, sizeof(def.name), "%s", role_key);
                coding_subagent_defs_priv_apply_json_overlay(
                    role_val, workspace_restricted, &def);
                ok = coding_sa_is_valid_agent_name(def.name);
            }
        } else {
            ok = coding_subagent_defs_priv_parse_json_obj(
                role_val, role_key, cfg_path, source, workspace_restricted, &def);
        }
        if (ok && !def_exists(out, *count, def.name)) {
            out[(*count)++] = def;
        }
    }
    csilk_json_free(doc);
}

static void
scan_agents_dir(const char*            dir_path,
                const char*            source,
                bool                   workspace_restricted,
                coding_subagent_def_t* out,
                size_t*                count,
                size_t                 max_items)
{
    if (!dir_path || !dir_path[0] || *count >= max_items) {
        return;
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return;
    }
    char           names[64][256];
    size_t         nfiles = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL && nfiles < 64) {
        const char* fn = ent->d_name;
        if (!fn || fn[0] == '.') {
            continue;
        }
        size_t fl = strlen(fn);
        bool   is_md = (fl >= 4 && strcasecmp(fn + fl - 3, ".md") == 0);
        bool   is_toml = (fl >= 6 && strcasecmp(fn + fl - 5, ".toml") == 0);
        if (!is_md && !is_toml) {
            continue;
        }
        snprintf(names[nfiles++], sizeof(names[0]), "%s", fn);
    }
    closedir(d);

    for (size_t i = 0; i < nfiles; i++) {
        for (size_t j = i + 1; j < nfiles; j++) {
            if (strcmp(names[i], names[j]) > 0) {
                char tmp[256];
                memcpy(tmp, names[i], sizeof(tmp));
                memcpy(names[i], names[j], sizeof(names[j]));
                memcpy(names[j], tmp, sizeof(tmp));
            }
        }
    }

    for (size_t i = 0; i < nfiles && *count < max_items; i++) {
        char fp[PATH_MAX];
        if (snprintf(fp, sizeof(fp), "%s/%s", dir_path, names[i]) >= (int)sizeof(fp)) {
            continue;
        }
        size_t                fl = strlen(names[i]);
        bool                  is_toml = (fl >= 6 && strcasecmp(names[i] + fl - 5, ".toml") == 0);
        coding_subagent_def_t def;
        bool                  parsed =
            is_toml ? coding_subagent_defs_priv_parse_toml_file(fp, source, workspace_restricted, &def)
                    : coding_subagent_defs_priv_parse_md_file(fp, source, workspace_restricted, &def);
        if (parsed) {
            if (!def_exists(out, *count, def.name)) {
                out[(*count)++] = def;
            }
        }
    }
}

size_t
coding_subagent_discover_defs(const char*            workspace_root,
                              coding_subagent_def_t* out,
                              size_t                 max_items)
{
    if (!out || max_items == 0) {
        return 0;
    }
    size_t count = 0;
    bool   ws_restricted =
        (workspace_root && workspace_root[0])
            ? pico_coding_config_is_workspace_restricted(workspace_root)
            : false;

    if (workspace_root && workspace_root[0]) {
        static const char* const k_ws_dirs[] = {
            ".pico-agent/agents",
            ".agents/agents",
            ".codex/agents",
        };
        for (size_t i = 0; i < sizeof(k_ws_dirs) / sizeof(k_ws_dirs[0]); i++) {
            char dir[PATH_MAX];
            if (snprintf(dir, sizeof(dir), "%s/%s", workspace_root, k_ws_dirs[i]) <
                (int)sizeof(dir)) {
                scan_agents_dir(dir, "workspace", ws_restricted, out, &count, max_items);
            }
        }
        char cfg_p[PATH_MAX];
        if (snprintf(cfg_p, sizeof(cfg_p), "%s/.pico-agent/config.toml", workspace_root) <
            (int)sizeof(cfg_p)) {
            scan_agents_from_config_file(
                cfg_p, true, "workspace", ws_restricted, out, &count, max_items);
        }
        if (snprintf(cfg_p, sizeof(cfg_p), "%s/.codex/config.toml", workspace_root) <
            (int)sizeof(cfg_p)) {
            scan_agents_from_config_file(
                cfg_p, true, "workspace", ws_restricted, out, &count, max_items);
        }
        if (snprintf(cfg_p, sizeof(cfg_p), "%s/.pico-agent/config.json", workspace_root) <
            (int)sizeof(cfg_p)) {
            scan_agents_from_config_file(
                cfg_p, false, "workspace", ws_restricted, out, &count, max_items);
        }
    }

    char pico_home[PATH_MAX];
    if (coding_sa_get_pico_home_sa(pico_home, sizeof(pico_home))) {
        char dir[PATH_MAX];
        if (snprintf(dir, sizeof(dir), "%s/agents", pico_home) < (int)sizeof(dir)) {
            scan_agents_dir(dir, "user", false, out, &count, max_items);
        }
        if (snprintf(dir, sizeof(dir), "%s/config.toml", pico_home) < (int)sizeof(dir)) {
            scan_agents_from_config_file(dir, true, "user", false, out, &count, max_items);
        }
        if (snprintf(dir, sizeof(dir), "%s/config.json", pico_home) < (int)sizeof(dir)) {
            scan_agents_from_config_file(dir, false, "user", false, out, &count, max_items);
        }
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        char dir[PATH_MAX];
        if (snprintf(dir, sizeof(dir), "%s/.agents/agents", home) < (int)sizeof(dir)) {
            scan_agents_dir(dir, "user", false, out, &count, max_items);
        }
        if (snprintf(dir, sizeof(dir), "%s/.codex/config.toml", home) < (int)sizeof(dir)) {
            scan_agents_from_config_file(dir, true, "user", false, out, &count, max_items);
        }
    }

    coding_subagent_def_t builtins[8];
    size_t                bcount = 0;
    init_builtin_defs(builtins, &bcount);
    for (size_t i = 0; i < bcount && count < max_items; i++) {
        if (!def_exists(out, count, builtins[i].name)) {
            out[count++] = builtins[i];
        }
    }
    return count;
}

bool
coding_subagent_find_def(const char*            workspace_root,
                         const char*            name,
                         coding_subagent_def_t* out)
{
    if (!name || !name[0] || !out) {
        return false;
    }
    coding_subagent_def_t defs[32];
    size_t                n = coding_subagent_discover_defs(workspace_root, defs, 32);
    for (size_t i = 0; i < n; i++) {
        if (strcasecmp(defs[i].name, name) == 0) {
            *out = defs[i];
            return true;
        }
    }
    return false;
}

int
coding_subagent_create_def_file(const char*       workspace_root,
                                bool              workspace_scope,
                                const char*       name,
                                const char*       description,
                                ai_sandbox_mode_t mode,
                                char*             out_path,
                                size_t            path_cap,
                                char*             err_buf,
                                size_t            err_cap)
{
    return coding_subagent_create_def_file_ex(workspace_root,
                                              workspace_scope,
                                              name,
                                              description,
                                              NULL,
                                              NULL,
                                              mode,
                                              out_path,
                                              path_cap,
                                              err_buf,
                                              err_cap);
}

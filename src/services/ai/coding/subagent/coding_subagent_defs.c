#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/subagent/coding_subagent_shared.h"
#include "cli/config/coding_config.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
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
             "General focused sub-task agent (read-only by default, explicit workspace-write supported)");
    snprintf(builtins[n].when_to_use,
             sizeof(builtins[n].when_to_use),
             "Focused self-contained sub-tasks that do not match a narrower specialist role.");
    builtins[n].auto_invoke = true;
    builtins[n].mode = AI_SANDBOX_READ_ONLY;
    builtins[n].has_mode = true;
    builtins[n].max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    snprintf(builtins[n].system_prompt,
             sizeof(builtins[n].system_prompt),
             "Focused delegated sub-task (return a concise, factual report with concrete file paths and line numbers):");
    snprintf(builtins[n].source, sizeof(builtins[n].source), "builtin");
    n++;

    memset(&builtins[n], 0, sizeof(builtins[n]));
    snprintf(builtins[n].name, sizeof(builtins[n].name), "explorer");
    snprintf(builtins[n].description,
             sizeof(builtins[n].description),
             "Fast read-only codebase researcher mapping files, symbols, and call paths");
    snprintf(builtins[n].when_to_use,
             sizeof(builtins[n].when_to_use),
             "Broad codebase exploration, architecture mapping, tracing call chains across modules, or investigating unfamiliar areas without polluting main context.");
    snprintf(builtins[n].triggers,
             sizeof(builtins[n].triggers),
             "architecture,codebase,how does,trace,call chain,call path,walk through,map out,overview,explore,survey,find all,across the repo,across the codebase,where is,investigate,root cause,diagnose,source code,analyze project,project structure,entire repo,cross-module,how it works");
    builtins[n].auto_invoke = true;
    builtins[n].mode = AI_SANDBOX_READ_ONLY;
    builtins[n].has_mode = true;
    builtins[n].max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    snprintf(builtins[n].tools,
             sizeof(builtins[n].tools),
             "read_file,list_dir,find_files,search_files,file_outline,view_image,list_mcp_resources,list_mcp_resource_templates,read_mcp_resource");
    snprintf(builtins[n].system_prompt,
             sizeof(builtins[n].system_prompt),
             "Explorer subagent (read-only): quickly map relevant files, symbols, call paths, and concrete line numbers. Do not edit files.");
    snprintf(builtins[n].source, sizeof(builtins[n].source), "builtin");
    n++;

    memset(&builtins[n], 0, sizeof(builtins[n]));
    snprintf(builtins[n].name, sizeof(builtins[n].name), "reviewer");
    snprintf(builtins[n].description,
             sizeof(builtins[n].description),
             "Read-only code and diff reviewer checking bugs, security risks, and regressions");
    snprintf(builtins[n].when_to_use,
             sizeof(builtins[n].when_to_use),
             "Code review, PR/diff inspection, security audit, bug hunting, memory/concurrency checks, or independent post-edit regression review.");
    snprintf(builtins[n].triggers,
             sizeof(builtins[n].triggers),
             "code review,review,audit,security,vulnerability,regression,inspect diff,git diff,pull request,check bugs,find bugs,memory leak,race condition,deadlock,edge case,security check,security vulnerability,inspect,double-check,hidden risk");
    builtins[n].auto_invoke = true;
    builtins[n].mode = AI_SANDBOX_READ_ONLY;
    builtins[n].has_mode = true;
    builtins[n].max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    snprintf(builtins[n].tools,
             sizeof(builtins[n].tools),
             "read_file,list_dir,find_files,search_files,file_outline,shell_exec,shell_command,exec_command,write_stdin,run_checks,list_mcp_resources,list_mcp_resource_templates,read_mcp_resource");
    snprintf(builtins[n].system_prompt,
             sizeof(builtins[n].system_prompt),
             "Reviewer subagent (read-only): inspect code and diff for bugs, security risks, edge cases, and regressions. Report findings ordered by severity with file:line references.");
    snprintf(builtins[n].source, sizeof(builtins[n].source), "builtin");
    n++;

    memset(&builtins[n], 0, sizeof(builtins[n]));
    snprintf(builtins[n].name, sizeof(builtins[n].name), "worker");
    snprintf(builtins[n].description,
             sizeof(builtins[n].description),
             "Bounded implementation agent that edits files and runs verification checks");
    snprintf(builtins[n].when_to_use,
             sizeof(builtins[n].when_to_use),
             "Bounded multi-file implementation, refactoring, migration, or parallel test writing (requires parent sandbox != read-only and approval_policy == never).");
    snprintf(builtins[n].triggers,
             sizeof(builtins[n].triggers),
             "refactor,migrate,batch edit,parallel fix,parallel implement,multi-file,add unit tests,write tests,add tests");
    builtins[n].auto_invoke = true;
    builtins[n].mode = AI_SANDBOX_WORKSPACE_WRITE;
    builtins[n].has_mode = true;
    builtins[n].max_turns = 12;
    snprintf(builtins[n].system_prompt,
             sizeof(builtins[n].system_prompt),
             "Worker subagent: complete the bounded implementation task cleanly, verify relevant checks, and report exact changed files and results.");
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
parse_agent_def_file(const char*            path,
                     const char*            source,
                     bool                   workspace_restricted,
                     coding_subagent_def_t* out)
{
    FILE* f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 65536) {
        fclose(f);
        return false;
    }
    size_t sz = (size_t)st.st_size;
    char*  buf = (char*)malloc(sz + 1);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t rd = fread(buf, 1, sz, f);
    fclose(f);
    buf[rd] = '\0';

    memset(out, 0, sizeof(*out));
    snprintf(out->source, sizeof(out->source), "%s", source);
    snprintf(out->path, sizeof(out->path), "%s", path);
    out->mode = AI_SANDBOX_READ_ONLY;
    out->has_mode = false;
    out->auto_invoke = true;
    out->max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;

    /* Default name from filename stem */
    const char* base = strrchr(path, '/');
    base = base ? base + 1 : path;
    snprintf(out->name, sizeof(out->name), "%.63s", base);
    char* dot = strrchr(out->name, '.');
    if (dot && strcasecmp(dot, ".md") == 0) {
        *dot = '\0';
    }

    const char* body = buf;
    if (strncmp(buf, "---\n", 4) == 0 || strncmp(buf, "---\r\n", 5) == 0) {
        const char* fm_start = (buf[3] == '\r') ? buf + 5 : buf + 4;
        const char* p = fm_start;
        const char* fm_end = NULL;
        while (*p) {
            if ((strncmp(p, "---\n", 4) == 0 || strncmp(p, "---\r\n", 5) == 0 ||
                 strcmp(p, "---") == 0) &&
                (p == fm_start || p[-1] == '\n')) {
                fm_end = p;
                break;
            }
            p++;
        }
        if (fm_end) {
            size_t fm_len = (size_t)(fm_end - fm_start);
            char*  fm = (char*)malloc(fm_len + 1);
            if (fm) {
                memcpy(fm, fm_start, fm_len);
                fm[fm_len] = '\0';
                char* saveptr = NULL;
                int   active_list = 0; /* 1=tools, 2=disallowed_tools, 3=triggers */
                for (char* line = strtok_r(fm, "\n", &saveptr);
                     line;
                     line = strtok_r(NULL, "\n", &saveptr)) {
                    size_t ll = strlen(line);
                    if (ll > 0 && line[ll - 1] == '\r') {
                        line[ll - 1] = '\0';
                    }
                    char* tr = coding_sa_trim_inplace(line);
                    if (!tr[0] || tr[0] == '#') {
                        continue;
                    }
                    if (active_list > 0 && tr[0] == '-' && (tr[1] == ' ' || tr[1] == '\t')) {
                        char* item = coding_sa_trim_inplace(tr + 1);
                        if (active_list == 1) {
                            coding_sa_append_csv_token(out->tools, sizeof(out->tools), item);
                        } else if (active_list == 2) {
                            coding_sa_append_csv_token(
                                out->disallowed_tools, sizeof(out->disallowed_tools), item);
                        } else if (active_list == 3) {
                            coding_sa_append_csv_token(out->triggers, sizeof(out->triggers), item);
                        }
                        continue;
                    }
                    active_list = 0;
                    char* colon = strchr(tr, ':');
                    if (!colon) {
                        continue;
                    }
                    *colon = '\0';
                    char* key = coding_sa_trim_inplace(tr);
                    char* val = coding_sa_trim_inplace(colon + 1);
                    coding_sa_strip_quotes_inplace(val);
                    if (strcasecmp(key, "name") == 0 && val[0]) {
                        snprintf(out->name, sizeof(out->name), "%s", val);
                    } else if (strcasecmp(key, "description") == 0) {
                        snprintf(out->description, sizeof(out->description), "%s", val);
                    } else if (strcasecmp(key, "when_to_use") == 0 ||
                               strcasecmp(key, "when-to-use") == 0) {
                        snprintf(out->when_to_use, sizeof(out->when_to_use), "%s", val);
                    } else if (strcasecmp(key, "auto_invoke") == 0 ||
                               strcasecmp(key, "auto-invoke") == 0 ||
                               strcasecmp(key, "auto_delegate") == 0 ||
                               strcasecmp(key, "auto-delegate") == 0) {
                        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 ||
                            strcasecmp(val, "no") == 0 || strcasecmp(val, "off") == 0) {
                            out->auto_invoke = false;
                        } else {
                            out->auto_invoke = true;
                        }
                    } else if (strcasecmp(key, "triggers") == 0) {
                        if (!val[0]) {
                            active_list = 3;
                        } else {
                            char* tcopy = strdup(val);
                            if (tcopy) {
                                char* sp2 = NULL;
                                for (char* tok = strtok_r(tcopy, ",", &sp2);
                                     tok;
                                     tok = strtok_r(NULL, ",", &sp2)) {
                                    coding_sa_append_csv_token(out->triggers, sizeof(out->triggers), tok);
                                }
                                free(tcopy);
                            }
                        }
                    } else if (strcasecmp(key, "mode") == 0 && val[0]) {
                        out->mode = ai_sandbox_mode_from_string(val);
                        out->has_mode = true;
                    } else if (strcasecmp(key, "model") == 0 && val[0]) {
                        snprintf(out->model, sizeof(out->model), "%s", val);
                    } else if ((strcasecmp(key, "reasoning_effort") == 0 ||
                                strcasecmp(key, "effort") == 0) &&
                               val[0]) {
                        snprintf(out->reasoning_effort, sizeof(out->reasoning_effort), "%s", val);
                    } else if (strcasecmp(key, "max_turns") == 0 && val[0]) {
                        int mt = atoi(val);
                        if (mt >= 1 && mt <= 30) {
                            out->max_turns = mt;
                        }
                    } else if (strcasecmp(key, "tools") == 0) {
                        if (!val[0]) {
                            active_list = 1;
                        } else {
                            char* tcopy = strdup(val);
                            if (tcopy) {
                                char* sp2 = NULL;
                                for (char* tok = strtok_r(tcopy, ",", &sp2);
                                     tok;
                                     tok = strtok_r(NULL, ",", &sp2)) {
                                    coding_sa_append_csv_token(out->tools, sizeof(out->tools), tok);
                                }
                                free(tcopy);
                            }
                        }
                    } else if (strcasecmp(key, "disallowed_tools") == 0 ||
                               strcasecmp(key, "disallowed-tools") == 0) {
                        if (!val[0]) {
                            active_list = 2;
                        } else {
                            char* tcopy = strdup(val);
                            if (tcopy) {
                                char* sp2 = NULL;
                                for (char* tok = strtok_r(tcopy, ",", &sp2);
                                     tok;
                                     tok = strtok_r(NULL, ",", &sp2)) {
                                    coding_sa_append_csv_token(out->disallowed_tools,
                                                     sizeof(out->disallowed_tools),
                                                     tok);
                                }
                                free(tcopy);
                            }
                        }
                    }
                }
                free(fm);
            }
            body = fm_end + 3;
            if (*body == '\r') {
                body++;
            }
            if (*body == '\n') {
                body++;
            }
        }
    }

    while (*body == '\n' || *body == '\r') {
        body++;
    }
    snprintf(out->system_prompt, sizeof(out->system_prompt), "%s", body);
    coding_sa_trim_inplace(out->system_prompt);
    if (!out->description[0]) {
        snprintf(out->description,
                 sizeof(out->description),
                 "Custom %s agent (%s)",
                 source,
                 ai_sandbox_mode_to_string(out->mode));
    }

    /* Security: untrusted workspace definitions cannot escalate to write mode */
    if (strcmp(source, "workspace") == 0 && workspace_restricted) {
        out->mode = AI_SANDBOX_READ_ONLY;
        out->has_mode = true;
    }

    free(buf);
    return coding_sa_is_valid_agent_name(out->name);
}

static void
json_array_or_str_to_csv(const csilk_json_t* node, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!node) {
        return;
    }
    if (csilk_json_is_string(node)) {
        const char* s = csilk_json_string_value(node);
        if (s) {
            snprintf(out, cap, "%s", s);
        }
        return;
    }
    if (csilk_json_is_array(node)) {
        size_t pos = 0;
        size_t n = csilk_json_array_size(node);
        for (size_t i = 0; i < n && pos + 2 < cap; i++) {
            const char* s = csilk_json_string_value(csilk_json_array_get(node, i));
            if (!s || !s[0]) {
                continue;
            }
            if (pos > 0) {
                out[pos++] = ',';
            }
            size_t take = strlen(s);
            if (take > cap - 1 - pos) {
                take = cap - 1 - pos;
            }
            memcpy(out + pos, s, take);
            pos += take;
            out[pos] = '\0';
        }
    }
}

static void
apply_agent_json_overlay(const csilk_json_t*    doc,
                         bool                   workspace_restricted,
                         coding_subagent_def_t* out)
{
    if (!doc || !csilk_json_is_object(doc) || !out) {
        return;
    }
    const char* desc = csilk_json_get_string(doc, "description");
    if (desc && desc[0]) {
        snprintf(out->description, sizeof(out->description), "%s", desc);
    }
    const char* wtu = csilk_json_get_string(doc, "when_to_use");
    if (wtu && wtu[0]) {
        snprintf(out->when_to_use, sizeof(out->when_to_use), "%s", wtu);
    }
    if (csilk_json_get(doc, "triggers")) {
        out->triggers[0] = '\0';
        json_array_or_str_to_csv(csilk_json_get(doc, "triggers"), out->triggers, sizeof(out->triggers));
    }
    const csilk_json_t* ai_node = csilk_json_get(doc, "auto_invoke");
    if (ai_node && csilk_json_is_bool(ai_node)) {
        out->auto_invoke = csilk_json_bool_value(ai_node);
    }
    const char* sp = csilk_json_get_string(doc, "developer_instructions");
    if (!sp || !sp[0]) {
        sp = csilk_json_get_string(doc, "instructions");
    }
    if (!sp || !sp[0]) {
        sp = csilk_json_get_string(doc, "system_prompt");
    }
    if (sp && sp[0]) {
        snprintf(out->system_prompt, sizeof(out->system_prompt), "%s", sp);
    }
    const char* model = csilk_json_get_string(doc, "model");
    if (model && model[0]) {
        snprintf(out->model, sizeof(out->model), "%s", model);
    }
    const char* eff = csilk_json_get_string(doc, "model_reasoning_effort");
    if (!eff || !eff[0]) {
        eff = csilk_json_get_string(doc, "reasoning_effort");
    }
    if (eff && eff[0]) {
        snprintf(out->reasoning_effort, sizeof(out->reasoning_effort), "%s", eff);
    }
    const char* mode_s = csilk_json_get_string(doc, "sandbox_mode");
    if (!mode_s || !mode_s[0]) {
        mode_s = csilk_json_get_string(doc, "mode");
    }
    if (mode_s && mode_s[0]) {
        out->mode = ai_sandbox_mode_from_string(mode_s);
        out->has_mode = true;
    }
    const csilk_json_t* mt = csilk_json_get(doc, "max_turns");
    if (mt && csilk_json_is_number(mt)) {
        int v = (int)csilk_json_as_int64(mt, 0);
        if (v >= 1 && v <= 50) {
            out->max_turns = v;
        }
    }
    if (csilk_json_get(doc, "tools")) {
        out->tools[0] = '\0';
        json_array_or_str_to_csv(csilk_json_get(doc, "tools"), out->tools, sizeof(out->tools));
    }
    if (csilk_json_get(doc, "disallowed_tools")) {
        out->disallowed_tools[0] = '\0';
        json_array_or_str_to_csv(
            csilk_json_get(doc, "disallowed_tools"), out->disallowed_tools, sizeof(out->disallowed_tools));
    }
    if (workspace_restricted) {
        out->mode = AI_SANDBOX_READ_ONLY;
        out->has_mode = true;
    }
}

static bool
parse_agent_json_obj(const csilk_json_t*    doc,
                     const char*            default_name,
                     const char*            path,
                     const char*            source,
                     bool                   workspace_restricted,
                     coding_subagent_def_t* out)
{
    if (!doc || !csilk_json_is_object(doc) || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    snprintf(out->source, sizeof(out->source), "%s", source ? source : "workspace");
    snprintf(out->path, sizeof(out->path), "%s", path ? path : "");
    out->auto_invoke = true;

    const char* name = csilk_json_get_string(doc, "name");
    if (name && name[0]) {
        snprintf(out->name, sizeof(out->name), "%s", name);
    } else if (default_name && default_name[0]) {
        snprintf(out->name, sizeof(out->name), "%s", default_name);
    }
    apply_agent_json_overlay(doc, workspace_restricted, out);
    return coding_sa_is_valid_agent_name(out->name);
}

static bool
parse_agent_toml_file(const char*            path,
                      const char*            source,
                      bool                   workspace_restricted,
                      coding_subagent_def_t* out)
{
    csilk_json_t* doc = pico_coding_toml_parse_file(path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return false;
    }
    char        stem[64] = {0};
    const char* base = strrchr(path, '/');
    base = base ? (base + 1) : path;
    size_t bl = strlen(base);
    if (bl > 5 && strcasecmp(base + bl - 5, ".toml") == 0) {
        bl -= 5;
    }
    if (bl >= sizeof(stem)) {
        bl = sizeof(stem) - 1;
    }
    memcpy(stem, base, bl);
    stem[bl] = '\0';

    bool ok = parse_agent_json_obj(doc, stem, path, source, workspace_restricted, out);
    csilk_json_free(doc);
    return ok;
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
            if (parse_agent_toml_file(resolved_file, source, workspace_restricted, &def)) {
                snprintf(def.name, sizeof(def.name), "%s", role_key);
                apply_agent_json_overlay(role_val, workspace_restricted, &def);
                ok = coding_sa_is_valid_agent_name(def.name);
            }
        } else {
            ok = parse_agent_json_obj(role_val, role_key, cfg_path, source, workspace_restricted, &def);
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
    char names[64][256];
    size_t nfiles = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL && nfiles < 64) {
        const char* fn = ent->d_name;
        if (!fn || fn[0] == '.') {
            continue;
        }
        size_t fl = strlen(fn);
        bool is_md = (fl >= 4 && strcasecmp(fn + fl - 3, ".md") == 0);
        bool is_toml = (fl >= 6 && strcasecmp(fn + fl - 5, ".toml") == 0);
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
        size_t fl = strlen(names[i]);
        bool   is_toml = (fl >= 6 && strcasecmp(names[i] + fl - 5, ".toml") == 0);
        coding_subagent_def_t def;
        bool parsed = is_toml ? parse_agent_toml_file(fp, source, workspace_restricted, &def)
                              : parse_agent_def_file(fp, source, workspace_restricted, &def);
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
        if (snprintf(cfg_p, sizeof(cfg_p), "%s/.pico-agent/config.toml", workspace_root) < (int)sizeof(cfg_p)) {
            scan_agents_from_config_file(cfg_p, true, "workspace", ws_restricted, out, &count, max_items);
        }
        if (snprintf(cfg_p, sizeof(cfg_p), "%s/.codex/config.toml", workspace_root) < (int)sizeof(cfg_p)) {
            scan_agents_from_config_file(cfg_p, true, "workspace", ws_restricted, out, &count, max_items);
        }
        if (snprintf(cfg_p, sizeof(cfg_p), "%s/.pico-agent/config.json", workspace_root) < (int)sizeof(cfg_p)) {
            scan_agents_from_config_file(cfg_p, false, "workspace", ws_restricted, out, &count, max_items);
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

#include "cli/app_server/host/thread_host_ext_priv.h"
#include "cli/app_server/host/thread_host_files_priv.h"
#include "cli/config/coding_config.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/context/coding_memories.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

bool
th_resolve_optional_ws(thread_host_t*      h,
                       const csilk_json_t* params,
                       th_repo_target_t*   out,
                       bool*               out_has_project,
                       char*               err_buf,
                       size_t              err_cap)
{
    bool has_ref = params && (
        (csilk_json_get_string(params, "threadId") && csilk_json_get_string(params, "threadId")[0]) ||
        (csilk_json_get_string(params, "projectId") && csilk_json_get_string(params, "projectId")[0]) ||
        (csilk_json_get_string(params, "cwd") && csilk_json_get_string(params, "cwd")[0]));
    if (has_ref) {
        if (!th_resolve_repo_target(h, params, out, err_buf, err_cap)) return false;
        if (out_has_project) *out_has_project = true;
        return true;
    }
    memset(out, 0, sizeof(*out));
    const char* fallback = (h->opts.default_cwd && h->opts.default_cwd[0]) ? h->opts.default_cwd : h->pico_home;
    snprintf(out->cwd, sizeof(out->cwd), "%s", fallback);
    if (out_has_project) *out_has_project = false;
    th_resolve_effective_policy(h, NULL, false, AI_SANDBOX_WORKSPACE_WRITE, false, AI_APPROVAL_ON_REQUEST,
                                &out->sandbox, &out->approval, NULL, NULL, 0);
    return true;
}

static csilk_json_t*
build_exec_rules_json(const char* ws)
{
    pico_coding_config_t* cfg = (pico_coding_config_t*)calloc(1, sizeof(*cfg));
    csilk_json_t* arr = csilk_json_array();
    if (!cfg) return arr;
    pico_coding_config_load(ws, NULL, cfg);
    for (size_t i = 0; i < cfg->exec_rule_count; i++) {
        const ai_exec_policy_rule_t* r = &cfg->exec_rules[i];
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "prefix", r->prefix);
        const char* act = r->action == AI_EXEC_RULE_ALLOW ? "allow"
                        : (r->action == AI_EXEC_RULE_FORBID ? "forbid" : "prompt");
        csilk_json_add_string(o, "action", act);
        if (r->justification[0]) csilk_json_add_string(o, "justification", r->justification);
        csilk_json_array_append(arr, o);
    }
    free(cfg);
    return arr;
}

static void
handle_exec_policy_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err); return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "rules", build_exec_rules_json(has_proj ? t.proj_path : NULL));
    th_send_result(h, id_node, res);
}

static void
handle_exec_policy_add(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* prefix = params ? csilk_json_get_string(params, "prefix") : NULL;
    const char* act_s = params ? csilk_json_get_string(params, "action") : NULL;
    const char* scope = params ? csilk_json_get_string(params, "scope") : NULL;
    if (!prefix || !prefix[0] || !act_s || !act_s[0]) {
        th_send_error(h, id_node, -32602, "prefix and action are required"); return;
    }
    ai_exec_rule_action_t act = AI_EXEC_RULE_NONE;
    if (strcasecmp(act_s, "allow") == 0) act = AI_EXEC_RULE_ALLOW;
    else if (strcasecmp(act_s, "prompt") == 0) act = AI_EXEC_RULE_PROMPT;
    else if (strcasecmp(act_s, "forbid") == 0 || strcasecmp(act_s, "deny") == 0) act = AI_EXEC_RULE_FORBID;
    if (act == AI_EXEC_RULE_NONE) {
        th_send_error(h, id_node, -32602, "action must be allow, prompt, or forbid"); return;
    }
    bool is_ws = (scope && strcmp(scope, "workspace") == 0);
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err); return;
    }
    if (is_ws && (!has_proj || t.sandbox == AI_SANDBOX_READ_ONLY)) {
        th_send_error(h, id_node, -32003, "cannot modify workspace exec policy in read-only sandbox"); return;
    }
    if (pico_coding_config_persist_exec_rule(prefix, act, is_ws, is_ws ? t.proj_path : NULL, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32000, err[0] ? err : "failed to persist rule"); return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_array(res, "rules", build_exec_rules_json(has_proj ? t.proj_path : NULL));
    th_send_result(h, id_node, res);
}

static void
handle_exec_policy_remove(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* prefix = params ? csilk_json_get_string(params, "prefix") : NULL;
    const char* scope = params ? csilk_json_get_string(params, "scope") : NULL;
    if (!prefix || !prefix[0]) { th_send_error(h, id_node, -32602, "prefix is required"); return; }
    bool is_ws = (scope && strcmp(scope, "workspace") == 0);
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err); return;
    }
    if (is_ws && (!has_proj || t.sandbox == AI_SANDBOX_READ_ONLY)) {
        th_send_error(h, id_node, -32003, "cannot modify workspace exec policy in read-only sandbox"); return;
    }
    if (pico_coding_config_remove_exec_rule(prefix, is_ws, is_ws ? t.proj_path : NULL, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32004, err[0] ? err : "rule not found"); return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_array(res, "rules", build_exec_rules_json(has_proj ? t.proj_path : NULL));
    th_send_result(h, id_node, res);
}

static void
handle_exec_policy_check(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* cmd = params ? csilk_json_get_string(params, "command") : NULL;
    if (!cmd || !cmd[0]) { th_send_error(h, id_node, -32602, "command is required"); return; }
    bool allow_net = params ? (csilk_json_get_bool(params, "allowNetwork") != 0) : false;
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err); return;
    }
    pico_coding_config_t* cfg = (pico_coding_config_t*)calloc(1, sizeof(*cfg));
    if (cfg) {
        pico_coding_config_load(has_proj ? t.proj_path : NULL, h->opts.profile, cfg);
        coding_exec_policy_set_rules(cfg->exec_rules, cfg->exec_rule_count);
        free(cfg);
    }
    csilk_json_t* args = csilk_json_object();
    csilk_json_add_string(args, "command", cmd);
    csilk_json_add_bool(args, "allow_network", allow_net);
    coding_exec_policy_eval_t ev;
    coding_exec_policy_evaluate("shell_exec", args, t.sandbox, t.approval, NULL, &ev);
    csilk_json_free(args);

    const char* rule_str = ev.matched_rule == AI_EXEC_RULE_ALLOW ? "allow"
                         : (ev.matched_rule == AI_EXEC_RULE_PROMPT ? "prompt"
                         : (ev.matched_rule == AI_EXEC_RULE_FORBID ? "forbid" : "none"));
    const char* decision = ev.matched_rule == AI_EXEC_RULE_FORBID ? "forbid"
                         : (ev.needs_approval ? "prompt" : "allow");
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "command", cmd);
    csilk_json_add_string(res, "decision", decision);
    csilk_json_add_bool(res, "needsApproval", ev.needs_approval);
    csilk_json_add_string(res, "matchedRule", rule_str);
    csilk_json_add_bool(res, "safeReadonly", ev.is_safe_readonly);
    csilk_json_add_bool(res, "dangerous", ev.is_dangerous);
    csilk_json_add_bool(res, "chained", ev.is_chained);
    csilk_json_add_string(res, "prefixKey", ev.prefix_key);
    csilk_json_add_string(res, "reason", ev.reason);
    csilk_json_add_string(res, "justification", ev.justification);
    th_send_result(h, id_node, res);
}

static csilk_json_t*
build_mcp_list_json(const char* ws)
{
    coding_local_mcp_server_info_t items[32];
    coding_local_mcp_status_t stats[32];
    size_t cnt = coding_local_mcp_list_servers(ws, items, 32);
    size_t scnt = coding_local_mcp_get_status_list(ws, stats, 32);
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", items[i].name);
        csilk_json_add_string(o, "transport", items[i].transport);
        csilk_json_add_string(o, "target", items[i].target);
        csilk_json_add_bool(o, "enabled", items[i].enabled);
        csilk_json_add_bool(o, "lazyStartup", items[i].lazy_startup);
        csilk_json_add_int(o, "timeoutMs", items[i].timeout_ms);
        const coding_local_mcp_status_t* st = NULL;
        for (size_t j = 0; j < scnt; j++) {
            if (strcmp(stats[j].name, items[i].name) == 0) { st = &stats[j]; break; }
        }
        csilk_json_add_string(o, "startupState", st ? st->startup_state : (items[i].enabled ? "idle" : "disabled"));
        csilk_json_add_string(o, "authStatus", st ? st->auth_status : "unsupported");
        csilk_json_add_int(o, "toolCount", st ? (int64_t)st->tool_count : 0);
        csilk_json_add_int(o, "resourceCount", st ? (int64_t)st->resource_count : 0);
        csilk_json_add_string(o, "lastError", st ? st->last_error : "");
        csilk_json_array_append(arr, o);
    }
    return arr;
}

static void
handle_mcp_rpc(thread_host_t* h, const csilk_json_t* id_node, const char* method, const csilk_json_t* params)
{
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err); return;
    }
    const char* ws = has_proj ? t.proj_path : t.cwd;
    if (strcmp(method, "workspace/mcp/list") == 0) {
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_array(res, "servers", build_mcp_list_json(ws));
        th_send_result(h, id_node, res);
    } else if (strcmp(method, "workspace/mcp/reload") == 0) {
        coding_local_mcp_invalidate_cache();
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        th_send_result(h, id_node, res);
    } else if (strcmp(method, "workspace/mcp/add") == 0) {
        const char* name = params ? csilk_json_get_string(params, "name") : NULL;
        const char* url = params ? csilk_json_get_string(params, "url") : NULL;
        const char* cmd = params ? csilk_json_get_string(params, "command") : NULL;
        const char* target = params ? csilk_json_get_string(params, "target") : NULL;
        const char* trans = params ? csilk_json_get_string(params, "transport") : NULL;
        bool is_http = (trans && strcasecmp(trans, "http") == 0) || (url && url[0]);
        const char* eff = is_http ? ((url && url[0]) ? url : target) : ((cmd && cmd[0]) ? cmd : target);
        if (!name || !name[0] || !eff || !eff[0]) {
            th_send_error(h, id_node, -32602, "name and command/url/target are required"); return;
        }
        const char* argv[32];
        size_t ac = 0;
        const csilk_json_t* aarr = csilk_json_get_array(params, "args");
        for (size_t i = 0; aarr && i < csilk_json_array_size(aarr) && ac < 32; i++) {
            const char* as = csilk_json_string_value(csilk_json_array_get(aarr, i));
            if (as) argv[ac++] = as;
        }
        int to = params ? (int)csilk_json_as_int64(csilk_json_get(params, "timeoutMs"), 15000) : 15000;
        if (coding_local_mcp_add_server_ex(name, eff, ac ? argv : NULL, ac, is_http, NULL, 0, NULL, 0,
                                           to > 0 ? to : 15000, err, sizeof(err)) != 0) {
            th_send_error(h, id_node, -32000, err[0] ? err : "failed to add MCP server"); return;
        }
        coding_local_mcp_invalidate_cache();
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        csilk_json_add_array(res, "servers", build_mcp_list_json(ws));
        th_send_result(h, id_node, res);
    } else if (strcmp(method, "workspace/mcp/remove") == 0) {
        const char* name = params ? csilk_json_get_string(params, "name") : NULL;
        if (!name || !name[0]) { th_send_error(h, id_node, -32602, "name is required"); return; }
        if (coding_local_mcp_remove_server(name, err, sizeof(err)) != 0) {
            th_send_error(h, id_node, -32004, err[0] ? err : "MCP server not found"); return;
        }
        coding_local_mcp_invalidate_cache();
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        csilk_json_add_array(res, "servers", build_mcp_list_json(ws));
        th_send_result(h, id_node, res);
    } else if (strcmp(method, "workspace/mcp/toggle") == 0) {
        const char* name = params ? csilk_json_get_string(params, "name") : NULL;
        const csilk_json_t* en = params ? csilk_json_get(params, "enabled") : NULL;
        if (!name || !name[0] || !en || !csilk_json_is_bool(en)) {
            th_send_error(h, id_node, -32602, "name and enabled are required"); return;
        }
        if (coding_local_mcp_set_enabled(name, csilk_json_bool_value(en), err, sizeof(err)) != 0) {
            th_send_error(h, id_node, -32004, err[0] ? err : "failed to toggle MCP server"); return;
        }
        coding_local_mcp_invalidate_cache();
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        csilk_json_add_array(res, "servers", build_mcp_list_json(ws));
        th_send_result(h, id_node, res);
    } else if (strcmp(method, "workspace/mcp/test") == 0) {
        const char* name = params ? csilk_json_get_string(params, "name") : NULL;
        if (!name || !name[0]) { th_send_error(h, id_node, -32602, "name is required"); return; }
        size_t tcnt = 0;
        bool ok = (coding_local_mcp_test_server(ws, name, &tcnt, err, sizeof(err)) == 0);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", ok);
        csilk_json_add_int(res, "toolCount", (int64_t)tcnt);
        csilk_json_add_string(res, "error", ok ? "" : (err[0] ? err : "connection failed"));
        th_send_result(h, id_node, res);
    } else if (strcmp(method, "workspace/mcp/resources") == 0) {
        const char* srv_name = params ? csilk_json_get_string(params, "server") : NULL;
        char* raw = coding_local_mcp_list_resources(ws, srv_name, err, sizeof(err));
        if (!raw) { th_send_error(h, id_node, -32005, err[0] ? err : "failed to list MCP resources"); return; }
        csilk_json_t* parsed = csilk_json_parse(raw);
        free(raw);
        th_send_result(h, id_node, parsed ? parsed : csilk_json_object());
    }
}

static void
handle_memories_rpc(thread_host_t* h, const csilk_json_t* id_node, const char* method, const csilk_json_t* params)
{
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err); return;
    }
    if (strcmp(method, "workspace/memories/list") == 0) {
        bool inc_g = (params && csilk_json_get(params, "includeGlobal"))
                         ? (csilk_json_get_bool(params, "includeGlobal") != 0) : true;
        coding_memory_entry_t* items = (coding_memory_entry_t*)calloc(CODING_MEMORY_MAX_ENTRIES, sizeof(*items));
        size_t cnt = 0;
        if (items) coding_memories_list(t.cwd, inc_g, items, CODING_MEMORY_MAX_ENTRIES, &cnt);
        csilk_json_t* arr = csilk_json_array();
        for (size_t i = 0; i < cnt; i++) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "id", items[i].id);
            csilk_json_add_string(o, "scope", items[i].scope);
            csilk_json_add_string(o, "workspaceRoot", items[i].workspace_root);
            csilk_json_add_string(o, "category", items[i].category);
            csilk_json_add_string(o, "content", items[i].content);
            csilk_json_add_bool(o, "pinned", items[i].pinned);
            csilk_json_add_int(o, "createdAt", items[i].created_at);
            csilk_json_add_int(o, "updatedAt", items[i].updated_at);
            csilk_json_array_append(arr, o);
        }
        free(items);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_array(res, "memories", arr);
        th_send_result(h, id_node, res);
    } else if (strcmp(method, "workspace/memories/save") == 0) {
        const char* scope = (params && csilk_json_get_string(params, "scope")) ? csilk_json_get_string(params, "scope") : "workspace";
        const char* cat = (params && csilk_json_get_string(params, "category")) ? csilk_json_get_string(params, "category") : "general";
        const char* content = params ? csilk_json_get_string(params, "content") : NULL;
        bool pinned = params ? (csilk_json_get_bool(params, "pinned") != 0) : false;
        char id[32] = {0};
        if (coding_memories_save(t.cwd, scope, cat, content, pinned, id, sizeof(id), err, sizeof(err)) != 0) {
            th_send_error(h, id_node, -32602, err[0] ? err : "failed to save memory"); return;
        }
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        csilk_json_add_string(res, "id", id);
        th_send_result(h, id_node, res);
    } else if (strcmp(method, "workspace/memories/delete") == 0) {
        const char* mid = params ? csilk_json_get_string(params, "id") : NULL;
        if (coding_memories_delete(mid, err, sizeof(err)) != 0) {
            th_send_error(h, id_node, -32602, err[0] ? err : "failed to delete memory"); return;
        }
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        th_send_result(h, id_node, res);
    } else if (strcmp(method, "workspace/memories/clear") == 0) {
        bool inc_g = params ? (csilk_json_get_bool(params, "includeGlobal") != 0) : false;
        size_t removed = 0;
        if (coding_memories_clear(t.cwd, inc_g, &removed, err, sizeof(err)) != 0) {
            th_send_error(h, id_node, -32000, err[0] ? err : "failed to clear memories"); return;
        }
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        csilk_json_add_int(res, "removed", (int64_t)removed);
        th_send_result(h, id_node, res);
    }
}

static void
add_suggestion(csilk_json_t* arr, const char* id, const char* kind, const char* title,
               const char* subtitle, const char* action, const char* prompt, const char* skill_name)
{
    if (csilk_json_array_size(arr) >= 6) return;
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "id", id);
    csilk_json_add_string(o, "kind", kind);
    csilk_json_add_string(o, "title", title);
    csilk_json_add_string(o, "subtitle", subtitle ? subtitle : "");
    if (action) csilk_json_add_string(o, "action", action);
    if (prompt) csilk_json_add_string(o, "prompt", prompt);
    if (skill_name) csilk_json_add_string(o, "skillName", skill_name);
    csilk_json_array_append(arr, o);
}

static void
handle_suggestions(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err); return;
    }
    csilk_json_t* arr = csilk_json_array();
    if (has_proj) {
        char* branch = NULL;
        char* status = NULL;
        coding_get_git_diff(t.cwd, &branch, &status, NULL);
        if (status && status[0]) {
            int lines = 0;
            for (const char* p = status; *p; p++) if (*p == '\n') lines++;
            if (status[strlen(status) - 1] != '\n') lines++;
            char sub[192];
            snprintf(sub, sizeof(sub), "%d changed path(s)%s%s", lines,
                     (branch && branch[0]) ? " on " : "", (branch && branch[0]) ? branch : "");
            add_suggestion(arr, "git-review", "action", "Review uncommitted changes", sub, "open-diff", NULL, NULL);
            add_suggestion(arr, "git-review-prompt", "prompt", "Ask agent to review diff",
                           "Summarize risks and bugs in current changes", NULL,
                           "Review my current uncommitted git diff for bugs, edge cases, and style issues.", NULL);
        }
        free(branch);
        free(status);

        char trust[16] = {0};
        pico_coding_config_get_trust(t.proj_path, trust, sizeof(trust));
        if (!trust[0] || strcmp(trust, "unset") == 0 || strcmp(trust, "untrusted") == 0) {
            char sub[128];
            snprintf(sub, sizeof(sub), "Workspace is currently %s", trust[0] ? trust : "unset");
            add_suggestion(arr, "trust-review", "action", "Review workspace trust", sub, "open-settings-trust", NULL, NULL);
        }
    }
    coding_skill_meta_t skills[16];
    size_t scnt = coding_skills_discover(has_proj ? t.cwd : NULL, skills, 16);
    for (size_t i = 0; i < scnt && i < 3; i++) {
        char sid[96], sprompt[600];
        snprintf(sid, sizeof(sid), "skill-%.88s", skills[i].name);
        if (skills[i].default_prompt[0]) snprintf(sprompt, sizeof(sprompt), "%s", skills[i].default_prompt);
        else snprintf(sprompt, sizeof(sprompt), "$%.128s ", skills[i].name);
        add_suggestion(arr, sid, "skill", skills[i].display_name[0] ? skills[i].display_name : skills[i].name,
                       skills[i].short_description[0] ? skills[i].short_description : skills[i].description,
                       NULL, sprompt, skills[i].name);
    }
    if (has_proj) {
        coding_memory_entry_t mems[4];
        size_t mcnt = 0;
        coding_memories_list(t.cwd, false, mems, 4, &mcnt);
        if (mcnt == 0) {
            add_suggestion(arr, "mem-add", "action", "Add project memory",
                           "Save build commands or conventions for future threads", "open-memories", NULL, NULL);
        }
        char inst[4][PATH_MAX];
        if (coding_discover_instruction_files(t.cwd, inst, 4) == 0) {
            add_suggestion(arr, "agents-md", "prompt", "Draft AGENTS.md",
                           "No project instructions file detected", NULL,
                           "Inspect this repository and draft a concise AGENTS.md covering architecture, build/test commands, and conventions.", NULL);
        }
    }
    if (csilk_json_array_size(arr) < 5) {
        add_suggestion(arr, "starter-arch", "prompt", "Explain codebase architecture",
                       "Map modules, entry points, and data flow", NULL,
                       "Give me a concise architectural overview of this project, its main modules, and how to run tests.", NULL);
    }
    if (csilk_json_array_size(arr) < 5) {
        add_suggestion(arr, "starter-tests", "prompt", "Run tests and report health",
                       "Verify current build and test suite status", NULL,
                       "Find the project's test command, run it, and summarize any failures or warnings.", NULL);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "suggestions", arr);
    th_send_result(h, id_node, res);
}

bool
th_dispatch_ext_request(thread_host_t*      h,
                        const csilk_json_t* id_node,
                        const char*         method,
                        const csilk_json_t* params)
{
    if (strcmp(method, "workspace/skills/list") == 0) th_handle_skills_list(h, id_node, params);
    else if (strcmp(method, "workspace/skills/read") == 0) th_handle_skills_read(h, id_node, params);
    else if (strcmp(method, "workspace/skills/save") == 0) th_handle_skills_save(h, id_node, params);
    else if (strcmp(method, "workspace/skills/delete") == 0) th_handle_skills_delete(h, id_node, params);
    else if (strcmp(method, "workspace/plugins/list") == 0) th_handle_plugins_list(h, id_node, params);
    else if (strcmp(method, "workspace/plugins/install") == 0) th_handle_plugins_install(h, id_node, params);
    else if (strcmp(method, "workspace/plugins/toggle") == 0) th_handle_plugins_toggle(h, id_node, params);
    else if (strcmp(method, "workspace/plugins/uninstall") == 0) th_handle_plugins_uninstall(h, id_node, params);
    else if (strcmp(method, "workspace/plugins/trust") == 0) th_handle_plugins_trust(h, id_node, params);
    else if (strcmp(method, "workspace/config/read") == 0) th_handle_config_read(h, id_node, params);
    else if (strcmp(method, "workspace/config/update") == 0) th_handle_config_update(h, id_node, params);
    else if (strcmp(method, "workspace/config/trust") == 0) th_handle_config_trust(h, id_node, params);
    else if (strcmp(method, "workspace/features/update") == 0) th_handle_features_update(h, id_node, params);
    else if (strcmp(method, "workspace/hooks/list") == 0) th_handle_hooks_list(h, id_node, params);
    else if (strcmp(method, "workspace/models/list") == 0) th_handle_models_list(h, id_node);
    else if (strcmp(method, "workspace/doctor/run") == 0) th_handle_doctor_run(h, id_node, params);
    else if (strcmp(method, "workspace/execPolicy/list") == 0) handle_exec_policy_list(h, id_node, params);
    else if (strcmp(method, "workspace/execPolicy/add") == 0) handle_exec_policy_add(h, id_node, params);
    else if (strcmp(method, "workspace/execPolicy/remove") == 0) handle_exec_policy_remove(h, id_node, params);
    else if (strcmp(method, "workspace/execPolicy/check") == 0) handle_exec_policy_check(h, id_node, params);
    else if (strncmp(method, "workspace/mcp/", 14) == 0) handle_mcp_rpc(h, id_node, method, params);
    else if (strncmp(method, "workspace/memories/", 19) == 0) handle_memories_rpc(h, id_node, method, params);
    else if (strcmp(method, "workspace/file/list") == 0) th_handle_file_list(h, id_node, params);
    else if (strcmp(method, "workspace/file/read") == 0) th_handle_file_read(h, id_node, params);
    else if (strcmp(method, "workspace/suggestions") == 0) handle_suggestions(h, id_node, params);
    else if (th_dispatch_automation_request(h, id_node, method, params)) return true;
    else return false;
    return true;
}

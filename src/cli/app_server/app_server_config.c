#include "cli/app_server/app_server_priv.h"
#include "cli/exec/coding_cli.h"
#include "cli/config/coding_config.h"
#include "cli/config/coding_config_priv.h"
#include "cli/session/coding_session.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/model/vision.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/web_search_tool.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static csilk_json_t*
build_providers_json(ai_config_t* cfg)
{
    csilk_json_t* arr = csilk_json_array();
    if (!cfg || !cfg->providers) {
        return arr;
    }
    for (int i = 0; i < cfg->provider_count; i++) {
        const ai_provider_t* p = &cfg->providers[i];
        csilk_json_t*        obj = csilk_json_object();
        csilk_json_add_string(obj, "provider_id", p->id);
        csilk_json_add_string(obj, "provider_name", p->name[0] ? p->name : p->id);
        csilk_json_t* models = csilk_json_array();
        for (int j = 0; j < p->model_count; j++) {
            if (p->models[j] && p->models[j][0]) {
                csilk_json_array_append(models, csilk_json_string_new(p->models[j]));
            }
        }
        csilk_json_add_array(obj, "models", models);
        csilk_json_array_append(arr, obj);
    }
    return arr;
}

static csilk_json_t*
build_features_json_locked(const app_server_t* srv)
{
    csilk_json_t* f = csilk_json_object();
    csilk_json_add_bool(f, "web_search", srv->enable_web_search);
    csilk_json_add_bool(f, "hooks", coding_hooks_is_enabled());
    csilk_json_add_bool(f, "mcp_pool", coding_local_mcp_is_pool_enabled());
    csilk_json_add_bool(f, "mcp_lazy_startup", coding_local_mcp_is_lazy_startup());
    csilk_json_add_bool(f, "auto_compact", srv->coding_cfg.auto_compact_pct >= 0);
    csilk_json_add_bool(f, "bell", srv->coding_cfg.has_bell ? srv->coding_cfg.bell : false);
    csilk_json_add_bool(f,
                        "thinking",
                        srv->coding_cfg.has_thinking ? srv->coding_cfg.enable_thinking : false);
    csilk_json_add_bool(f,
                        "subagents",
                        srv->coding_cfg.has_subagents_enabled ? srv->coding_cfg.subagents_enabled
                                                              : true);
    csilk_json_add_bool(f,
                        "memories",
                        srv->coding_cfg.has_memories_enabled ? srv->coding_cfg.memories_enabled
                                                             : true);
    return f;
}

void
app_srv_handle_initialize(app_server_t* srv, const csilk_json_t* id_node)
{
    ai_config_t*  cfg = ai_config_acquire();
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "server", "pico-agent-app-server");
    csilk_json_add_string(res, "version", "1.0.0");

    pthread_mutex_lock(&srv->state_lock);
    char* branch = NULL;
    char* status = NULL;
    char  ws_copy[PATH_MAX];
    char  sid_copy[64];
    char  trust_lvl[16] = {0};
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    snprintf(sid_copy, sizeof(sid_copy), "%s", srv->session_id);
    pico_coding_config_get_trust(srv->workspace_root, trust_lvl, sizeof(trust_lvl));
    coding_get_git_diff(srv->workspace_root, &branch, &status, NULL);
    csilk_json_add_string(res, "session_id", srv->session_id);
    csilk_json_add_string(res, "threadId", srv->session_id);
    csilk_json_add_string(res, "workspace_root", srv->workspace_root);
    csilk_json_add_string(res, "sandbox_mode", ai_sandbox_mode_to_string(srv->sandbox));
    csilk_json_add_string(res, "approval_policy", ai_approval_policy_to_string(srv->approval));
    csilk_json_add_string(res, "reasoning_effort", srv->coding_cfg.reasoning_effort[0] ? srv->coding_cfg.reasoning_effort : "auto");
    csilk_json_add_string(res, "service_tier", srv->coding_cfg.service_tier[0] ? srv->coding_cfg.service_tier : "auto");
    csilk_json_add_string(res, "model_reasoning_summary", srv->coding_cfg.model_reasoning_summary[0] ? srv->coding_cfg.model_reasoning_summary : "auto");
    csilk_json_add_string(res, "personality", srv->coding_cfg.personality[0] ? srv->coding_cfg.personality : "pragmatic");
    csilk_json_add_bool(res, "web_search", srv->enable_web_search);
    csilk_json_add_int(res, "hooks_count", (int64_t)coding_hooks_total_count());
    {
        int    eff_cw = coding_compact_resolve_context_window_for_model(
            srv->coding_cfg.context_window, srv->coding_cfg.model);
        int    ac_pct = srv->coding_cfg.auto_compact_pct == 0 ? 80 : (srv->coding_cfg.auto_compact_pct < 0 ? 0 : srv->coding_cfg.auto_compact_pct);
        size_t est_tok = coding_compact_estimate_history_tokens(srv->history);
        size_t eff_tok = coding_compact_effective_context_tokens(est_tok, srv->last_prompt_tokens);
        int    ctx_pct = (int)((eff_tok * 100) / (size_t)eff_cw);
        if (ctx_pct > 100) {
            ctx_pct = 100;
        }
        csilk_json_add_int(res, "context_window", eff_cw);
        csilk_json_add_int(res, "auto_compact_pct", ac_pct);
        csilk_json_add_number(res, "context_tokens", (double)eff_tok);
        csilk_json_add_int(res, "context_pct", ctx_pct);
    }
    csilk_json_add_object(res, "features", build_features_json_locked(srv));
    csilk_json_add_string(res, "trust_level", trust_lvl[0] ? trust_lvl : "unset");
    csilk_json_add_bool(res, "bwrap_available", coding_bwrap_available());
    csilk_json_add_bool(res, "landlock_available", coding_landlock_available());
    csilk_json_add_int(res, "landlock_abi", coding_landlock_abi_version());
    csilk_json_add_string(res, "sandbox_backend", app_srv_effective_sandbox_backend(srv->sandbox));
    csilk_json_add_string(res, "git_branch", branch ? branch : "");
    csilk_json_add_string(res, "git_status", status ? status : "");
    free(branch);
    free(status);
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_add_string(res, "default_provider", cfg ? cfg->default_provider : "");
    csilk_json_add_string(res, "default_model", cfg ? cfg->default_model : "");
    csilk_json_add_array(res, "providers", build_providers_json(cfg));
    if (cfg) {
        ai_config_release(cfg);
    }
    char* hook_ctx = NULL;
    coding_hooks_run_session_start(ws_copy, sid_copy, "startup", &hook_ctx);
    if (hook_ctx && hook_ctx[0]) {
        csilk_json_add_string(res, "session_start_context", hook_ctx);
    }
    free(hook_ctx);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_config_read(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    bool include_layers = params ? csilk_json_as_bool(csilk_json_get(params, "includeLayers"), false) : false;
    bool exclude_origins = params ? csilk_json_as_bool(csilk_json_get(params, "excludeOrigins"), false) : false;
    pthread_mutex_lock(&srv->state_lock);
    char                 ws_copy[PATH_MAX];
    char                 prof_copy[64];
    ai_sandbox_mode_t    sb = srv->sandbox;
    ai_approval_policy_t ap = srv->approval;
    size_t               dir_cnt = srv->extra_writable_dir_count;
    char                 dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    for (size_t i = 0; i < dir_cnt; i++) {
        snprintf(dirs[i], PATH_MAX, "%s", srv->extra_writable_dirs[i]);
    }
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    snprintf(prof_copy, sizeof(prof_copy), "%s", srv->profile);
    pico_coding_config_t cfg_copy = srv->coding_cfg;
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* add_arr = csilk_json_array();
    for (size_t i = 0; i < dir_cnt; i++) {
        csilk_json_array_append(add_arr, csilk_json_string_new(dirs[i]));
    }
    char          inst_paths[34][PATH_MAX];
    size_t        inst_cnt = coding_discover_instruction_files(ws_copy, inst_paths, 34);
    csilk_json_t* inst_arr = csilk_json_array();
    for (size_t i = 0; i < inst_cnt; i++) {
        csilk_json_array_append(inst_arr, csilk_json_string_new(inst_paths[i]));
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "profile", prof_copy[0] ? prof_copy : cfg_copy.profile);
    csilk_json_add_string(res, "provider", cfg_copy.provider);
    csilk_json_add_string(res, "model", cfg_copy.model);
    csilk_json_add_string(res, "reasoning_effort", cfg_copy.reasoning_effort);
    csilk_json_add_string(res, "service_tier", cfg_copy.service_tier[0] ? cfg_copy.service_tier : "auto");
    csilk_json_add_string(res, "model_reasoning_summary", cfg_copy.model_reasoning_summary[0] ? cfg_copy.model_reasoning_summary : "auto");
    csilk_json_add_string(res, "personality", cfg_copy.personality[0] ? cfg_copy.personality : "pragmatic");
    csilk_json_add_string(res, "sandbox_mode", ai_sandbox_mode_to_string(sb));
    csilk_json_add_string(res, "approval_policy", ai_approval_policy_to_string(ap));
    csilk_json_add_bool(res, "web_search", srv->enable_web_search);
    csilk_json_add_int(res, "hooks_count", (int64_t)coding_hooks_total_count());
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t* feat_obj = build_features_json_locked(srv);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_add_object(res, "features", feat_obj);
    csilk_json_add_int(res, "auto_compact_pct", cfg_copy.auto_compact_pct == 0 ? 80 : (cfg_copy.auto_compact_pct < 0 ? 0 : cfg_copy.auto_compact_pct));
    csilk_json_add_string(res, "env_policy", ai_env_policy_mode_to_string(cfg_copy.env_policy.mode));
    csilk_json_add_string(res, "trust_level", cfg_copy.workspace_trust_level[0] ? cfg_copy.workspace_trust_level : "unset");
    csilk_json_add_bool(res, "sandbox_network_access", cfg_copy.has_sandbox_network ? cfg_copy.sandbox_network_access : false);
    csilk_json_add_int(res, "project_doc_max_bytes", cfg_copy.project_doc_max_bytes > 0 ? cfg_copy.project_doc_max_bytes : 32768);
    csilk_json_add_string(res, "model_verbosity", cfg_copy.model_verbosity[0] ? cfg_copy.model_verbosity : "default");
    csilk_json_add_string(res, "history_persistence", cfg_copy.history_disabled ? "none" : "save-all");
    csilk_json_add_bool(res, "tui_mouse_scroll", cfg_copy.tui_mouse_scroll);
    csilk_json_add_string(res,
                          "subagent_auto_mode",
                          cfg_copy.has_subagent_auto_mode ? cfg_copy.subagent_auto_mode : "auto");
    csilk_json_add_array(res, "add_dirs", add_arr);
    csilk_json_add_array(res, "instruction_files", inst_arr);

    /* Codex v2 ConfigReadResponse fields: config, origins, layers */
    csilk_json_t* v2_cfg = csilk_json_object();
    csilk_json_add_string(v2_cfg, "model", cfg_copy.model);
    csilk_json_add_string(v2_cfg, "provider", cfg_copy.provider);
    csilk_json_add_string(v2_cfg, "sandbox_mode", ai_sandbox_mode_to_string(sb));
    csilk_json_add_string(v2_cfg, "approval_policy", ai_approval_policy_to_string(ap));
    csilk_json_add_string(v2_cfg, "reasoning_effort", cfg_copy.reasoning_effort);
    csilk_json_add_string(v2_cfg, "service_tier", cfg_copy.service_tier[0] ? cfg_copy.service_tier : "auto");
    csilk_json_add_string(v2_cfg, "model_reasoning_summary", cfg_copy.model_reasoning_summary[0] ? cfg_copy.model_reasoning_summary : "auto");
    csilk_json_add_string(v2_cfg, "personality", cfg_copy.personality[0] ? cfg_copy.personality : "pragmatic");
    csilk_json_add_string(v2_cfg, "profile", prof_copy[0] ? prof_copy : cfg_copy.profile);
    csilk_json_add_int(v2_cfg, "max_turns", cfg_copy.max_turns > 0 ? cfg_copy.max_turns : AI_CODING_DEFAULT_MAX_TURNS);
    csilk_json_add_bool(v2_cfg, "web_search", srv->enable_web_search);
    csilk_json_add_bool(v2_cfg, "tui_mouse_scroll", cfg_copy.tui_mouse_scroll);
    csilk_json_add_bool(v2_cfg, "tui_alt_screen", cfg_copy.has_tui_alt_screen ? cfg_copy.tui_alt_screen : true);
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_add_object(v2_cfg, "features", build_features_json_locked(srv));
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* v2_cfg_layer = include_layers ? csilk_json_copy(v2_cfg) : NULL;
    csilk_json_add_object(res, "config", v2_cfg);

    csilk_json_t* origins = csilk_json_object();
    if (!exclude_origins) {
        const char* keys[10] = {
            "model", "provider", "sandbox_mode", "approval_policy",
            "reasoning_effort", "service_tier", "max_turns", "web_search",
            "personality", "sandbox_network_access"};
        pico_cfg_origin_t korig[10] = {
            cfg_copy.origin_model, cfg_copy.origin_provider, cfg_copy.origin_sandbox,
            cfg_copy.origin_approval, cfg_copy.origin_reasoning_effort, cfg_copy.origin_service_tier,
            cfg_copy.origin_max_turns, cfg_copy.origin_web_search, cfg_copy.origin_personality,
            cfg_copy.origin_sandbox_network};
        for (int ki = 0; ki < 10; ki++) {
            csilk_json_t* oe = csilk_json_object();
            csilk_json_t* onm = csilk_json_object();
            csilk_json_add_string(onm, "type", pico_cfg_origin_to_string(korig[ki]));
            csilk_json_add_object(oe, "name", onm);
            csilk_json_add_string(oe, "version", "v2");
            csilk_json_add_object(origins, keys[ki], oe);
        }
    }
    csilk_json_add_object(res, "origins", origins);
    if (include_layers) {
        csilk_json_t* layers = csilk_json_array();
        if (cfg_copy.active_layer_count > 0) {
            for (size_t li = 0; li < cfg_copy.active_layer_count; li++) {
                csilk_json_t* ul = csilk_json_object();
                csilk_json_t* unm = csilk_json_object();
                csilk_json_add_string(unm, "type", cfg_copy.active_layer_types[li]);
                csilk_json_add_string(unm, "path", cfg_copy.active_layer_paths[li]);
                csilk_json_add_object(ul, "name", unm);
                csilk_json_add_string(ul, "version", "v2");
                csilk_json_add_object(ul, "config", csilk_json_copy(v2_cfg_layer));
                csilk_json_array_append(layers, ul);
            }
            csilk_json_free(v2_cfg_layer);
        } else {
            csilk_json_t* ul = csilk_json_object();
            csilk_json_t* unm = csilk_json_object();
            csilk_json_add_string(unm, "type", "default");
            csilk_json_add_object(ul, "name", unm);
            csilk_json_add_string(ul, "version", "v2");
            csilk_json_add_object(ul, "config", v2_cfg_layer);
            csilk_json_array_append(layers, ul);
        }
        csilk_json_add_array(res, "layers", layers);
    } else {
        csilk_json_add_null(res, "layers");
    }
    app_srv_send_result_with_id(srv, id_node, res);
}

static void
cfg_compute_version_str(const csilk_json_t* doc, char* out, size_t cap)
{
    uint64_t h = 1469598103934665603ULL;
    if (doc) {
        char* s = csilk_json_serialize(doc, NULL);
        if (s) {
            for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
                h ^= *p;
                h *= 1099511628211ULL;
            }
            free(s);
        }
    }
    snprintf(out, cap, "%016llx", (unsigned long long)h);
}

static bool
cfg_apply_dotted_edit(csilk_json_t* doc, const char* key_path, const csilk_json_t* val)
{
    if (!doc || !key_path || !key_path[0] || !val) {
        return false;
    }
    const char* dot = strchr(key_path, '.');
    if (!dot) {
        csilk_json_t* vcp = csilk_json_copy((csilk_json_t*)val);
        if (!vcp) {
            return false;
        }
        if (!csilk_json_replace_object(doc, key_path, vcp)) {
            csilk_json_free(vcp);
            return false;
        }
        return true;
    }
    char head[128];
    size_t hlen = (size_t)(dot - key_path);
    if (hlen == 0 || hlen >= sizeof(head)) {
        return false;
    }
    memcpy(head, key_path, hlen);
    head[hlen] = '\0';
    csilk_json_t* sub = csilk_json_get_object(doc, head);
    csilk_json_t* next_sub = (sub && csilk_json_is_object(sub))
                                 ? csilk_json_copy(sub)
                                 : csilk_json_object();
    bool ok = cfg_apply_dotted_edit(next_sub, dot + 1, val);
    if (ok) {
        csilk_json_replace_object(doc, head, next_sub);
    } else {
        csilk_json_free(next_sub);
    }
    return ok;
}

static bool
cfg_resolve_write_path(app_server_t* srv, const char* requested, char* out, size_t cap)
{
    char home[PATH_MAX] = {0};
    (void)pico_cfg_get_pico_home(home, sizeof(home));
    if (requested && requested[0]) {
        char ws[PATH_MAX];
        pthread_mutex_lock(&srv->state_lock);
        snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
        pthread_mutex_unlock(&srv->state_lock);
        bool ok_home = (home[0] && strncmp(requested, home, strlen(home)) == 0 && !strstr(requested, ".."));
        bool ok_ws = (ws[0] && strncmp(requested, ws, strlen(ws)) == 0 &&
                      strstr(requested, "/.pico-agent/") != NULL && !strstr(requested, ".."));
        if (!ok_home && !ok_ws) {
            return false;
        }
        return snprintf(out, cap, "%s", requested) < (int)cap;
    }
    if (!home[0]) {
        return false;
    }
    return snprintf(out, cap, "%s/config.json", home) < (int)cap;
}

static void
cfg_reload_into_srv(app_server_t* srv)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws[PATH_MAX];
    char prof[64];
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    snprintf(prof, sizeof(prof), "%s", srv->profile);
    pthread_mutex_unlock(&srv->state_lock);

    pico_coding_config_t next_cfg;
    pico_coding_config_load(ws, prof[0] ? prof : NULL, &next_cfg);
    coding_exec_policy_set_rules(next_cfg.exec_rules, next_cfg.exec_rule_count);
    coding_hooks_set(&next_cfg.hooks);
    if (next_cfg.has_hooks_enabled) {
        coding_hooks_set_enabled(next_cfg.hooks_enabled);
    }
    if (next_cfg.has_mcp_pool) {
        coding_local_mcp_set_pool_enabled(next_cfg.mcp_pool);
    }
    if (next_cfg.has_mcp_lazy_startup) {
        coding_local_mcp_set_lazy_startup(next_cfg.mcp_lazy_startup);
    }
    pthread_mutex_lock(&srv->state_lock);
    srv->coding_cfg = next_cfg;
    pthread_mutex_unlock(&srv->state_lock);
}

void
app_srv_handle_config_value_write(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char*         key_path = params ? csilk_json_get_string(params, "keyPath") : NULL;
    const csilk_json_t* val = params ? csilk_json_get(params, "value") : NULL;
    const char*         file_path = params ? csilk_json_get_string(params, "filePath") : NULL;
    const char*         exp_ver = params ? csilk_json_get_string(params, "expectedVersion") : NULL;
    if (!key_path || !key_path[0] || !val) {
        app_srv_send_error_with_id(srv, id_node, -32602, "keyPath and value are required");
        return;
    }
    char target[PATH_MAX];
    if (!cfg_resolve_write_path(srv, file_path, target, sizeof(target))) {
        app_srv_send_error_with_id(srv, id_node, -32003, "invalid or disallowed config filePath");
        return;
    }
    csilk_json_t* raw = pico_cfg_read_json_file(target);
    csilk_json_t* doc = (raw && csilk_json_is_object(raw)) ? csilk_json_copy(raw) : csilk_json_object();
    csilk_json_free(raw);
    if (!doc) {
        doc = csilk_json_object();
    }
    char cur_ver[32];
    cfg_compute_version_str(doc, cur_ver, sizeof(cur_ver));
    if (exp_ver && exp_ver[0] && strcmp(exp_ver, cur_ver) != 0) {
        csilk_json_free(doc);
        app_srv_send_error_with_id(srv, id_node, -32001, "config version conflict");
        return;
    }
    if (!cfg_apply_dotted_edit(doc, key_path, val) ||
        pico_cfg_write_json_file_atomic(target, doc) != 0) {
        csilk_json_free(doc);
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to write config value");
        return;
    }
    char new_ver[32];
    cfg_compute_version_str(doc, new_ver, sizeof(new_ver));
    csilk_json_free(doc);
    cfg_reload_into_srv(srv);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "filePath", target);
    csilk_json_add_string(res, "status", "ok");
    csilk_json_add_string(res, "version", new_ver);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_config_batch_write(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const csilk_json_t* edits = params ? csilk_json_get_array(params, "edits") : NULL;
    const char*         file_path = params ? csilk_json_get_string(params, "filePath") : NULL;
    const char*         exp_ver = params ? csilk_json_get_string(params, "expectedVersion") : NULL;
    if (!edits || !csilk_json_is_array(edits)) {
        app_srv_send_error_with_id(srv, id_node, -32602, "edits array is required");
        return;
    }
    char target[PATH_MAX];
    if (!cfg_resolve_write_path(srv, file_path, target, sizeof(target))) {
        app_srv_send_error_with_id(srv, id_node, -32003, "invalid or disallowed config filePath");
        return;
    }
    csilk_json_t* raw = pico_cfg_read_json_file(target);
    csilk_json_t* doc = (raw && csilk_json_is_object(raw)) ? csilk_json_copy(raw) : csilk_json_object();
    csilk_json_free(raw);
    if (!doc) {
        doc = csilk_json_object();
    }
    char cur_ver[32];
    cfg_compute_version_str(doc, cur_ver, sizeof(cur_ver));
    if (exp_ver && exp_ver[0] && strcmp(exp_ver, cur_ver) != 0) {
        csilk_json_free(doc);
        app_srv_send_error_with_id(srv, id_node, -32001, "config version conflict");
        return;
    }
    size_t n = csilk_json_array_size(edits);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* ed = csilk_json_array_get(edits, i);
        const char*         kp = ed ? csilk_json_get_string(ed, "keyPath") : NULL;
        const csilk_json_t* val = ed ? csilk_json_get(ed, "value") : NULL;
        if (!kp || !kp[0] || !val || !cfg_apply_dotted_edit(doc, kp, val)) {
            csilk_json_free(doc);
            app_srv_send_error_with_id(srv, id_node, -32602, "invalid edit in batchWrite");
            return;
        }
    }
    if (pico_cfg_write_json_file_atomic(target, doc) != 0) {
        csilk_json_free(doc);
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to persist config batchWrite");
        return;
    }
    char new_ver[32];
    cfg_compute_version_str(doc, new_ver, sizeof(new_ver));
    csilk_json_free(doc);
    cfg_reload_into_srv(srv);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "filePath", target);
    csilk_json_add_string(res, "status", "ok");
    csilk_json_add_string(res, "version", new_ver);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_config_mcp_reload(app_server_t* srv, const csilk_json_t* id_node)
{
    coding_local_mcp_invalidate_cache();
    cfg_reload_into_srv(srv);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "reloaded", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_config_requirements_read(app_server_t* srv, const csilk_json_t* id_node)
{
    csilk_json_t* res = csilk_json_object();
    pico_config_requirements_t* reqs =
        (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
    csilk_json_t* req_json = NULL;
    if (reqs) {
        if (pico_coding_requirements_load(reqs, false, NULL, 0) == 0 && reqs->loaded) {
            req_json = pico_coding_requirements_to_json(reqs);
        }
        free(reqs);
    }
    if (req_json) {
        csilk_json_add_object(res, "requirements", req_json);
    } else {
        csilk_json_add_null(res, "requirements");
    }
    csilk_json_add_bool(res, "supportsIndependentSpeedModes", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_config_update(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    if (!params || !csilk_json_is_object(params)) {
        app_srv_send_error_with_id(srv, id_node, -32602, "params object required");
        return;
    }
    /* Validate requested mutations against enterprise requirements before taking lock */
    {
        pico_config_requirements_t* reqs =
            (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
        if (reqs) {
            if (pico_coding_requirements_load(reqs, false, NULL, 0) == 0 && reqs->loaded) {
                const char* req_sb = csilk_json_get_string(params, "sandbox_mode");
                if (req_sb && req_sb[0]) {
                    ai_sandbox_mode_t m = ai_sandbox_mode_from_string(req_sb);
                    if (!pico_coding_requirements_allows_sandbox(reqs, m)) {
                        char emsg[256];
                        snprintf(emsg,
                                 sizeof(emsg),
                                 "sandbox_mode '%s' is disallowed by requirements (%.160s)",
                                 ai_sandbox_mode_to_string(m),
                                 reqs->source_path);
                        free(reqs);
                        app_srv_send_error_with_id(srv, id_node, -32003, emsg);
                        return;
                    }
                }
                const char* req_ap = csilk_json_get_string(params, "approval_policy");
                if (req_ap && req_ap[0]) {
                    ai_approval_policy_t p = ai_approval_policy_from_string(req_ap);
                    if (!pico_coding_requirements_allows_approval(reqs, p)) {
                        char emsg[256];
                        snprintf(emsg,
                                 sizeof(emsg),
                                 "approval_policy '%s' is disallowed by requirements (%.160s)",
                                 ai_approval_policy_to_string(p),
                                 reqs->source_path);
                        free(reqs);
                        app_srv_send_error_with_id(srv, id_node, -32003, emsg);
                        return;
                    }
                }
                const csilk_json_t* req_ws = csilk_json_get(params, "web_search");
                if (req_ws && csilk_json_is_bool(req_ws)) {
                    const char* target_wm = csilk_json_bool_value(req_ws) ? "live" : "disabled";
                    if (!pico_coding_requirements_allows_web_search(reqs, target_wm)) {
                        char emsg[256];
                        snprintf(emsg,
                                 sizeof(emsg),
                                 "web_search mode '%s' is disallowed by requirements (%.160s)",
                                 target_wm,
                                 reqs->source_path);
                        free(reqs);
                        app_srv_send_error_with_id(srv, id_node, -32003, emsg);
                        return;
                    }
                }
                const csilk_json_t* req_sna = csilk_json_get(params, "sandbox_network_access");
                if (req_sna && csilk_json_is_bool(req_sna) &&
                    !pico_coding_requirements_allows_sandbox_network(
                        reqs, csilk_json_bool_value(req_sna))) {
                    char emsg[256];
                    snprintf(emsg,
                             sizeof(emsg),
                             "sandbox_network_access=true is disallowed by requirements (%.160s)",
                             reqs->source_path);
                    free(reqs);
                    app_srv_send_error_with_id(srv, id_node, -32003, emsg);
                    return;
                }
            }
            free(reqs);
        }
    }
    pthread_mutex_lock(&srv->state_lock);
    const char* s = csilk_json_get_string(params, "sandbox_mode");
    if (s && s[0]) {
        srv->sandbox = ai_sandbox_mode_from_string(s);
    }
    s = csilk_json_get_string(params, "approval_policy");
    if (s && s[0]) {
        srv->approval = ai_approval_policy_from_string(s);
    }
    s = csilk_json_get_string(params, "provider");
    if (s && s[0]) {
        snprintf(srv->coding_cfg.provider, sizeof(srv->coding_cfg.provider), "%s", s);
    }
    s = csilk_json_get_string(params, "model");
    if (s && s[0]) {
        snprintf(srv->coding_cfg.model, sizeof(srv->coding_cfg.model), "%s", s);
    }
    s = csilk_json_get_string(params, "reasoning_effort");
    if (s && s[0]) {
        snprintf(srv->coding_cfg.reasoning_effort, sizeof(srv->coding_cfg.reasoning_effort), "%s", s);
    }
    s = csilk_json_get_string(params, "service_tier");
    if (s) {
        if (!s[0] || strcasecmp(s, "auto") == 0 || strcasecmp(s, "default") == 0 ||
            strcasecmp(s, "off") == 0) {
            srv->coding_cfg.service_tier[0] = '\0';
        } else if (strcasecmp(s, "fast") == 0 || strcasecmp(s, "on") == 0) {
            snprintf(srv->coding_cfg.service_tier, sizeof(srv->coding_cfg.service_tier), "fast");
        } else if (strcasecmp(s, "priority") == 0) {
            snprintf(srv->coding_cfg.service_tier, sizeof(srv->coding_cfg.service_tier), "priority");
        } else if (strcasecmp(s, "flex") == 0) {
            snprintf(srv->coding_cfg.service_tier, sizeof(srv->coding_cfg.service_tier), "flex");
        }
        coding_context_set_model_wire_opts(srv->coding_cfg.service_tier, NULL);
    }
    s = csilk_json_get_string(params, "model_reasoning_summary");
    if (s && s[0]) {
        if (strcasecmp(s, "auto") == 0 || strcasecmp(s, "concise") == 0 ||
            strcasecmp(s, "detailed") == 0 || strcasecmp(s, "none") == 0) {
            snprintf(srv->coding_cfg.model_reasoning_summary,
                     sizeof(srv->coding_cfg.model_reasoning_summary),
                     "%s",
                     s);
            coding_context_set_model_wire_opts(NULL, srv->coding_cfg.model_reasoning_summary);
        }
    }
    s = csilk_json_get_string(params, "personality");
    if (s && s[0]) {
        if (strcasecmp(s, "friendly") == 0) {
            snprintf(srv->coding_cfg.personality, sizeof(srv->coding_cfg.personality), "friendly");
        } else if (strcasecmp(s, "terse") == 0) {
            snprintf(srv->coding_cfg.personality, sizeof(srv->coding_cfg.personality), "terse");
        } else {
            snprintf(srv->coding_cfg.personality, sizeof(srv->coding_cfg.personality), "pragmatic");
        }
        coding_context_set_overrides(srv->coding_cfg.personality, NULL, NULL);
    }
    s = csilk_json_get_string(params, "developer_instructions");
    if (s) {
        snprintf(srv->coding_cfg.developer_instructions,
                 sizeof(srv->coding_cfg.developer_instructions),
                 "%s",
                 s);
        coding_context_set_overrides(NULL, srv->coding_cfg.developer_instructions, NULL);
    }
    const csilk_json_t* hk_n = csilk_json_get(params, "hooks_enabled");
    if (hk_n && csilk_json_is_bool(hk_n)) {
        coding_hooks_set_enabled(csilk_json_bool_value(hk_n));
    }
    const csilk_json_t* mp_n = csilk_json_get(params, "mcp_pool");
    if (mp_n && csilk_json_is_bool(mp_n)) {
        coding_local_mcp_set_pool_enabled(csilk_json_bool_value(mp_n));
    }
    const csilk_json_t* ws_n = csilk_json_get(params, "web_search");
    if (ws_n && csilk_json_is_bool(ws_n)) {
        bool bv = csilk_json_bool_value(ws_n);
        srv->enable_web_search = bv;
        if (bv) {
            if (strcmp(ai_web_search_get_mode(), "disabled") == 0) {
                ai_web_search_set_mode("live");
            }
        } else {
            ai_web_search_set_mode("disabled");
        }
    }
    const csilk_json_t* sna_n = csilk_json_get(params, "sandbox_network_access");
    if (sna_n && csilk_json_is_bool(sna_n)) {
        bool bv = csilk_json_bool_value(sna_n);
        srv->coding_cfg.has_sandbox_network = true;
        srv->coding_cfg.sandbox_network_access = bv;
        coding_sandbox_set_default_network_access(bv);
    }
    s = csilk_json_get_string(params, "model_verbosity");
    if (s && s[0]) {
        if (strcasecmp(s, "low") == 0) {
            snprintf(srv->coding_cfg.model_verbosity, sizeof(srv->coding_cfg.model_verbosity), "low");
        } else if (strcasecmp(s, "medium") == 0) {
            snprintf(srv->coding_cfg.model_verbosity, sizeof(srv->coding_cfg.model_verbosity), "medium");
        } else if (strcasecmp(s, "high") == 0) {
            snprintf(srv->coding_cfg.model_verbosity, sizeof(srv->coding_cfg.model_verbosity), "high");
        } else if (strcasecmp(s, "default") == 0 || strcasecmp(s, "auto") == 0) {
            srv->coding_cfg.model_verbosity[0] = '\0';
        }
        coding_context_set_verbosity(srv->coding_cfg.model_verbosity);
    }
    s = csilk_json_get_string(params, "subagent_auto_mode");
    if (s && s[0] && coding_subagent_auto_mode_is_valid(s)) {
        coding_subagent_auto_mode_t am = coding_subagent_auto_mode_from_string(s);
        const char*                 norm = coding_subagent_auto_mode_to_string(am);
        srv->coding_cfg.has_subagent_auto_mode = true;
        snprintf(srv->coding_cfg.subagent_auto_mode,
                 sizeof(srv->coding_cfg.subagent_auto_mode),
                 "%s",
                 norm);
        coding_subagent_set_auto_mode(am);
    }
    const csilk_json_t* pdmb_n = csilk_json_get(params, "project_doc_max_bytes");
    if (pdmb_n && csilk_json_is_number(pdmb_n)) {
        int v = (int)csilk_json_as_int64(pdmb_n, 0);
        if (v >= 4096 && v <= 131072) {
            srv->coding_cfg.project_doc_max_bytes = v;
            coding_context_set_doc_config((size_t)v,
                                          srv->coding_cfg.project_doc_fallback_filenames,
                                          srv->coding_cfg.project_doc_fallback_count);
        }
    }
    const csilk_json_t* dirs_n = csilk_json_get_array(params, "add_dirs");
    if (dirs_n && csilk_json_is_array(dirs_n)) {
        srv->extra_writable_dir_count = 0;
        size_t n = csilk_json_array_size(dirs_n);
        for (size_t i = 0; i < n && srv->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
            const char* d = csilk_json_string_value(csilk_json_array_get(dirs_n, i));
            if (d && d[0]) {
                snprintf(srv->extra_writable_dirs[srv->extra_writable_dir_count++], PATH_MAX, "%s", d);
            }
        }
    }
    pthread_mutex_unlock(&srv->state_lock);
    app_srv_handle_config_read(srv, id_node, NULL);
}

void
app_srv_handle_config_trust(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const csilk_json_t* tn = params ? csilk_json_get(params, "trusted") : NULL;
    if (!tn || !csilk_json_is_bool(tn)) {
        app_srv_send_error_with_id(srv, id_node, -32602, "params.trusted (boolean) is required");
        return;
    }
    bool trusted = csilk_json_bool_value(tn);
    char ws[PATH_MAX];
    char prof[64];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    snprintf(prof, sizeof(prof), "%s", srv->profile);
    pthread_mutex_unlock(&srv->state_lock);

    char err_buf[256] = {0};
    if (pico_coding_config_set_trust(ws, trusted, err_buf, sizeof(err_buf)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32000, err_buf[0] ? err_buf : "failed to update trust");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    pico_coding_config_load(ws, prof[0] ? prof : NULL, &srv->coding_cfg);
    coding_exec_policy_set_rules(srv->coding_cfg.exec_rules, srv->coding_cfg.exec_rule_count);
    coding_shell_env_policy_set(&srv->coding_cfg.env_policy);
    coding_hooks_set(&srv->coding_cfg.hooks);
    coding_sandbox_set_default_network_access(srv->coding_cfg.has_sandbox_network
                                                  ? srv->coding_cfg.sandbox_network_access
                                                  : false);
    coding_context_set_overrides(srv->coding_cfg.personality,
                                 srv->coding_cfg.developer_instructions,
                                 srv->coding_cfg.model_instructions_file);
    coding_context_set_doc_config((size_t)(srv->coding_cfg.project_doc_max_bytes > 0
                                               ? srv->coding_cfg.project_doc_max_bytes
                                               : 0),
                                  srv->coding_cfg.project_doc_fallback_filenames,
                                  srv->coding_cfg.project_doc_fallback_count);
    coding_context_set_verbosity(srv->coding_cfg.model_verbosity);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "trust_level", srv->coding_cfg.workspace_trust_level[0] ? srv->coding_cfg.workspace_trust_level : "unset");
    csilk_json_add_bool(res, "restricted", srv->coding_cfg.workspace_trust_restricted);
    pthread_mutex_unlock(&srv->state_lock);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_doctor_run(app_server_t* srv, const csilk_json_t* id_node)
{
    char              ws[PATH_MAX];
    char              prof[64];
    char              prov[64];
    ai_sandbox_mode_t sb;
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    snprintf(prof, sizeof(prof), "%s", srv->profile);
    snprintf(prov, sizeof(prov), "%s", srv->coding_cfg.provider);
    sb = srv->sandbox;
    pthread_mutex_unlock(&srv->state_lock);

    pico_coding_config_t cfg;
    pico_coding_config_load(ws, prof[0] ? prof : NULL, &cfg);
    char peff[64] = {0}, meff[128] = {0}, pwarn[256] = {0};
    bool prov_ready = pico_cli_check_provider_ready(
        prov[0] ? prov : NULL, peff, sizeof(peff), meff, sizeof(meff), pwarn, sizeof(pwarn));
    char inst_paths[34][PATH_MAX];
    size_t inst_cnt = coding_discover_instruction_files(ws, inst_paths, 34);
    coding_skill_meta_t skills[64];
    size_t skill_cnt = coding_skills_discover(ws, skills, 64);
    coding_prompt_meta_t prompts[64];
    size_t prompt_cnt = coding_prompts_discover(ws, prompts, 64);
    coding_local_mcp_server_info_t mcps[32];
    size_t mcp_cnt = coding_local_mcp_list_servers(ws, mcps, 32);
    coding_subagent_def_t sa_defs[32];
    size_t sa_def_cnt = coding_subagent_discover_defs(ws, sa_defs, 32);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", prov_ready);
    csilk_json_add_string(res, "workspace_root", ws);
    csilk_json_add_bool(res, "bwrap_available", coding_bwrap_available());
    csilk_json_add_bool(res, "landlock_available", coding_landlock_available());
    csilk_json_add_int(res, "landlock_abi", coding_landlock_abi_version());
    csilk_json_add_string(res, "sandbox_backend", app_srv_effective_sandbox_backend(sb));
    csilk_json_add_int(res,
                       "context_window",
                       coding_compact_resolve_context_window_for_model(
                           cfg.context_window, cfg.model[0] ? cfg.model : meff));
    csilk_json_add_string(res, "trust_level", cfg.workspace_trust_level[0] ? cfg.workspace_trust_level : "unset");
    csilk_json_add_bool(res, "restricted", cfg.workspace_trust_restricted);
    csilk_json_add_bool(res, "provider_ready", prov_ready);
    csilk_json_add_string(res, "provider", peff);
    csilk_json_add_string(res, "model", meff);
    csilk_json_add_string(res, "provider_warning", pwarn);
    csilk_json_add_int(res, "instruction_files", (int64_t)inst_cnt);
    csilk_json_add_int(res, "skills", (int64_t)skill_cnt);
    csilk_json_add_int(res, "prompts", (int64_t)prompt_cnt);
    csilk_json_add_int(res, "mcp_servers", (int64_t)mcp_cnt);
    csilk_json_add_int(res, "subagent_defs", (int64_t)sa_def_cnt);
    csilk_json_add_int(res, "exec_policy_rules", (int64_t)cfg.exec_rule_count);
    csilk_json_add_int(res, "hooks", (int64_t)coding_hooks_total_count());
    csilk_json_add_bool(res, "sandbox_network_access", cfg.has_sandbox_network ? cfg.sandbox_network_access : false);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_exec_policy_check(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* cmd = params ? csilk_json_get_string(params, "command") : NULL;
    if (!cmd || !cmd[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "command is required");
        return;
    }
    bool allow_net = params ? csilk_json_as_bool(csilk_json_get(params, "allow_network"), false) : false;
    pthread_mutex_lock(&srv->state_lock);
    ai_sandbox_mode_t    sb = srv->sandbox;
    ai_approval_policy_t ap = srv->approval;
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* args = csilk_json_object();
    csilk_json_add_string(args, "command", cmd);
    csilk_json_add_bool(args, "allow_network", allow_net);
    coding_exec_policy_eval_t ev;
    coding_exec_policy_evaluate("shell_exec", args, sb, ap, NULL, &ev);
    csilk_json_free(args);

    const char* rule_str = (ev.matched_rule == AI_EXEC_RULE_ALLOW)
                               ? "allow"
                               : ((ev.matched_rule == AI_EXEC_RULE_PROMPT)
                                      ? "prompt"
                                      : ((ev.matched_rule == AI_EXEC_RULE_FORBID) ? "forbid" : "none"));
    const char* decision = (ev.matched_rule == AI_EXEC_RULE_FORBID)
                               ? "forbid"
                               : (ev.needs_approval ? "prompt" : "allow");
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "command", cmd);
    csilk_json_add_string(res, "decision", decision);
    csilk_json_add_bool(res, "needs_approval", ev.needs_approval);
    csilk_json_add_string(res, "matched_rule", rule_str);
    csilk_json_add_bool(res, "safe_readonly", ev.is_safe_readonly);
    csilk_json_add_bool(res, "dangerous", ev.is_dangerous);
    csilk_json_add_bool(res, "chained", ev.is_chained);
    csilk_json_add_string(res, "prefix_key", ev.prefix_key);
    csilk_json_add_string(res, "reason", ev.reason);
    csilk_json_add_string(res, "justification", ev.justification);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_features_list(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t* f = build_features_json_locked(srv);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "features", f);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_features_update(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!name || !name[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "name is required");
        return;
    }
    bool enabled = params ? csilk_json_as_bool(csilk_json_get(params, "enabled"), false) : false;
    char err[256] = {0};
    if (pico_coding_config_set_feature(name, enabled, false, NULL, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32602, err[0] ? err : "unknown feature");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    if (strcmp(name, "web_search") == 0) {
        srv->enable_web_search = enabled;
        srv->coding_cfg.has_web_search = true;
        srv->coding_cfg.web_search = enabled;
        if (enabled) {
            if (!srv->coding_cfg.web_search_mode[0] ||
                strcmp(srv->coding_cfg.web_search_mode, "disabled") == 0) {
                snprintf(srv->coding_cfg.web_search_mode,
                         sizeof(srv->coding_cfg.web_search_mode),
                         "live");
            }
            if (strcmp(ai_web_search_get_mode(), "disabled") == 0) {
                ai_web_search_set_mode("live");
            }
        } else {
            snprintf(srv->coding_cfg.web_search_mode,
                     sizeof(srv->coding_cfg.web_search_mode),
                     "disabled");
            ai_web_search_set_mode("disabled");
        }
    } else if (strcmp(name, "hooks") == 0) {
        coding_hooks_set_enabled(enabled);
        srv->coding_cfg.has_hooks_enabled = true;
        srv->coding_cfg.hooks_enabled = enabled;
    } else if (strcmp(name, "mcp_pool") == 0) {
        coding_local_mcp_set_pool_enabled(enabled);
        srv->coding_cfg.has_mcp_pool = true;
        srv->coding_cfg.mcp_pool = enabled;
    } else if (strcmp(name, "mcp_lazy_startup") == 0) {
        coding_local_mcp_set_lazy_startup(enabled);
        srv->coding_cfg.has_mcp_lazy_startup = true;
        srv->coding_cfg.mcp_lazy_startup = enabled;
    } else if (strcmp(name, "auto_compact") == 0) {
        srv->coding_cfg.auto_compact_pct = enabled ? 80 : -1;
    } else if (strcmp(name, "bell") == 0) {
        srv->coding_cfg.has_bell = true;
        srv->coding_cfg.bell = enabled;
    } else if (strcmp(name, "thinking") == 0) {
        srv->coding_cfg.has_thinking = true;
        srv->coding_cfg.enable_thinking = enabled;
    } else if (strcmp(name, "subagents") == 0) {
        srv->coding_cfg.has_subagents_enabled = true;
        srv->coding_cfg.subagents_enabled = enabled;
    } else if (strcmp(name, "memories") == 0) {
        srv->coding_cfg.has_memories_enabled = true;
        srv->coding_cfg.memories_enabled = enabled;
        coding_context_set_memories_config(enabled, srv->coding_cfg.memories_max_bytes);
    }
    csilk_json_t* f = build_features_json_locked(srv);
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "features", f);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_hooks_list(app_server_t* srv, const csilk_json_t* id_node)
{
    ai_coding_hooks_t hk;
    coding_hooks_get(&hk);
    csilk_json_t* pre = csilk_json_array();
    csilk_json_t* pre_matchers = csilk_json_array();
    csilk_json_t* post = csilk_json_array();
    csilk_json_t* post_matchers = csilk_json_array();
    csilk_json_t* stop = csilk_json_array();
    csilk_json_t* pre_compact = csilk_json_array();
    csilk_json_t* post_compact = csilk_json_array();
    csilk_json_t* session_start = csilk_json_array();
    csilk_json_t* session_end = csilk_json_array();
    csilk_json_t* user_prompt_submit = csilk_json_array();
    csilk_json_t* subagent_start = csilk_json_array();
    csilk_json_t* subagent_start_matchers = csilk_json_array();
    csilk_json_t* subagent_stop = csilk_json_array();
    csilk_json_t* subagent_stop_matchers = csilk_json_array();
    csilk_json_t* permission_request = csilk_json_array();
    csilk_json_t* permission_request_matchers = csilk_json_array();
    csilk_json_t* notification = csilk_json_array();
    csilk_json_t* notification_matchers = csilk_json_array();
    csilk_json_t* elicitation = csilk_json_array();
    csilk_json_t* elicitation_matchers = csilk_json_array();
    for (size_t i = 0; i < hk.pre_tool_use_count; i++) {
        csilk_json_array_append(pre, csilk_json_string_new(hk.pre_tool_use[i]));
        csilk_json_array_append(pre_matchers, csilk_json_string_new(hk.pre_tool_matchers[i]));
    }
    for (size_t i = 0; i < hk.post_tool_use_count; i++) {
        csilk_json_array_append(post, csilk_json_string_new(hk.post_tool_use[i]));
        csilk_json_array_append(post_matchers, csilk_json_string_new(hk.post_tool_matchers[i]));
    }
    for (size_t i = 0; i < hk.stop_count; i++) {
        csilk_json_array_append(stop, csilk_json_string_new(hk.stop[i]));
    }
    for (size_t i = 0; i < hk.pre_compact_count; i++) {
        csilk_json_array_append(pre_compact, csilk_json_string_new(hk.pre_compact[i]));
    }
    for (size_t i = 0; i < hk.post_compact_count; i++) {
        csilk_json_array_append(post_compact, csilk_json_string_new(hk.post_compact[i]));
    }
    for (size_t i = 0; i < hk.session_start_count; i++) {
        csilk_json_array_append(session_start, csilk_json_string_new(hk.session_start[i]));
    }
    for (size_t i = 0; i < hk.session_end_count; i++) {
        csilk_json_array_append(session_end, csilk_json_string_new(hk.session_end[i]));
    }
    for (size_t i = 0; i < hk.user_prompt_submit_count; i++) {
        csilk_json_array_append(user_prompt_submit, csilk_json_string_new(hk.user_prompt_submit[i]));
    }
    for (size_t i = 0; i < hk.subagent_start_count; i++) {
        csilk_json_array_append(subagent_start, csilk_json_string_new(hk.subagent_start[i]));
        csilk_json_array_append(subagent_start_matchers, csilk_json_string_new(hk.subagent_start_matchers[i]));
    }
    for (size_t i = 0; i < hk.subagent_stop_count; i++) {
        csilk_json_array_append(subagent_stop, csilk_json_string_new(hk.subagent_stop[i]));
        csilk_json_array_append(subagent_stop_matchers, csilk_json_string_new(hk.subagent_stop_matchers[i]));
    }
    for (size_t i = 0; i < hk.permission_request_count; i++) {
        csilk_json_array_append(permission_request, csilk_json_string_new(hk.permission_request[i]));
        csilk_json_array_append(permission_request_matchers, csilk_json_string_new(hk.permission_request_matchers[i]));
    }
    for (size_t i = 0; i < hk.notification_count; i++) {
        csilk_json_array_append(notification, csilk_json_string_new(hk.notification[i]));
        csilk_json_array_append(notification_matchers, csilk_json_string_new(hk.notification_matchers[i]));
    }
    for (size_t i = 0; i < hk.elicitation_count; i++) {
        csilk_json_array_append(elicitation, csilk_json_string_new(hk.elicitation[i]));
        csilk_json_array_append(elicitation_matchers, csilk_json_string_new(hk.elicitation_matchers[i]));
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "enabled", coding_hooks_is_enabled());
    csilk_json_add_array(res, "pre_tool_use", pre);
    csilk_json_add_array(res, "pre_tool_matchers", pre_matchers);
    csilk_json_add_array(res, "post_tool_use", post);
    csilk_json_add_array(res, "post_tool_matchers", post_matchers);
    csilk_json_add_array(res, "stop", stop);
    csilk_json_add_array(res, "pre_compact", pre_compact);
    csilk_json_add_array(res, "post_compact", post_compact);
    csilk_json_add_array(res, "session_start", session_start);
    csilk_json_add_array(res, "session_end", session_end);
    csilk_json_add_array(res, "user_prompt_submit", user_prompt_submit);
    csilk_json_add_array(res, "subagent_start", subagent_start);
    csilk_json_add_array(res, "subagent_start_matchers", subagent_start_matchers);
    csilk_json_add_array(res, "subagent_stop", subagent_stop);
    csilk_json_add_array(res, "subagent_stop_matchers", subagent_stop_matchers);
    csilk_json_add_array(res, "permission_request", permission_request);
    csilk_json_add_array(res, "permission_request_matchers", permission_request_matchers);
    csilk_json_add_array(res, "notification", notification);
    csilk_json_add_array(res, "notification_matchers", notification_matchers);
    csilk_json_add_array(res, "elicitation", elicitation);
    csilk_json_add_array(res, "elicitation_matchers", elicitation_matchers);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_sandbox_status(app_server_t* srv, const csilk_json_t* id_node)
{
    char                 ws[PATH_MAX];
    char                 trust_lvl[16] = {0};
    ai_sandbox_mode_t    sb;
    ai_approval_policy_t ap;
    bool                 net_access = false;
    bool                 restricted = false;
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    sb = srv->sandbox;
    ap = srv->approval;
    net_access = srv->coding_cfg.has_sandbox_network ? srv->coding_cfg.sandbox_network_access : false;
    restricted = srv->coding_cfg.workspace_trust_restricted;
    pthread_mutex_unlock(&srv->state_lock);
    pico_coding_config_get_trust(ws, trust_lvl, sizeof(trust_lvl));

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "sandbox_mode", ai_sandbox_mode_to_string(sb));
    csilk_json_add_string(res, "approval_policy", ai_approval_policy_to_string(ap));
    csilk_json_add_string(res, "sandbox_backend", app_srv_effective_sandbox_backend(sb));
    csilk_json_add_bool(res, "bwrap_available", coding_bwrap_available());
    csilk_json_add_bool(res, "bwrap_unshare_pid", coding_bwrap_unshare_pid_available());
    csilk_json_add_bool(res, "landlock_available", coding_landlock_available());
    csilk_json_add_int(res, "landlock_abi", coding_landlock_abi_version());
    csilk_json_add_bool(res, "sandbox_network_access", net_access);
    csilk_json_add_string(res, "trust_level", trust_lvl[0] ? trust_lvl : "unset");
    csilk_json_add_bool(res, "restricted", restricted);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_model_list(app_server_t* srv, const csilk_json_t* id_node)
{
    ai_config_t*  cfg = ai_config_acquire();
    csilk_json_t* models = csilk_json_array();
    if (cfg && cfg->providers) {
        for (int i = 0; i < cfg->provider_count; i++) {
            const ai_provider_t* prov = &cfg->providers[i];
            for (int j = 0; j < prov->model_count; j++) {
                const char* m = prov->models[j];
                if (!m || !m[0]) {
                    continue;
                }
                csilk_json_t* item = csilk_json_object();
                csilk_json_add_string(item, "provider", prov->id);
                csilk_json_add_string(item, "model", m);
                csilk_json_add_int(item, "context_window", coding_compact_model_context_window(m));
                csilk_json_array_append(models, item);
            }
        }
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "default_provider", cfg ? cfg->default_provider : "");
    csilk_json_add_string(res, "default_model", cfg ? cfg->default_model : "");
    csilk_json_add_array(res, "models", models);
    csilk_json_add_array(res, "providers", build_providers_json(cfg));
    if (cfg) {
        ai_config_release(cfg);
    }
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_exec_policy_list(app_server_t* srv, const csilk_json_t* id_node)
{
    ai_exec_policy_rule_t rules[AI_MAX_EXEC_POLICY_RULES];
    size_t                cnt = coding_exec_policy_get_rules(rules, AI_MAX_EXEC_POLICY_RULES);
    csilk_json_t*         arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "prefix", rules[i].prefix);
        const char* act = rules[i].action == AI_EXEC_RULE_ALLOW ? "allow" :
                          (rules[i].action == AI_EXEC_RULE_FORBID ? "forbid" : "prompt");
        csilk_json_add_string(o, "action", act);
        if (rules[i].justification[0]) {
            csilk_json_add_string(o, "justification", rules[i].justification);
        }
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "rules", arr);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_exec_policy_add(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* prefix = params ? csilk_json_get_string(params, "prefix") : NULL;
    const char* act_s = params ? csilk_json_get_string(params, "action") : NULL;
    if (!prefix || !prefix[0] || !act_s || !act_s[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "prefix and action are required");
        return;
    }
    ai_exec_rule_action_t act = AI_EXEC_RULE_NONE;
    if (strcasecmp(act_s, "allow") == 0) act = AI_EXEC_RULE_ALLOW;
    else if (strcasecmp(act_s, "prompt") == 0) act = AI_EXEC_RULE_PROMPT;
    else if (strcasecmp(act_s, "forbid") == 0 || strcasecmp(act_s, "deny") == 0) act = AI_EXEC_RULE_FORBID;
    if (act == AI_EXEC_RULE_NONE) {
        app_srv_send_error_with_id(srv, id_node, -32602, "action must be allow, prompt, or forbid");
        return;
    }
    char ws_copy[PATH_MAX];
    char err[256] = {0};
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    if (pico_coding_config_persist_exec_rule(prefix, act, false, ws_copy, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32000, err[0] ? err : "failed to persist rule");
        return;
    }
    pico_coding_config_t cfg;
    pico_coding_config_load(ws_copy, NULL, &cfg);
    coding_exec_policy_set_rules(cfg.exec_rules, cfg.exec_rule_count);
    app_srv_handle_exec_policy_list(srv, id_node);
}

void
app_srv_handle_exec_policy_remove(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* prefix = params ? csilk_json_get_string(params, "prefix") : NULL;
    if (!prefix || !prefix[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "prefix is required");
        return;
    }
    char ws_copy[PATH_MAX];
    char err[256] = {0};
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    if (pico_coding_config_remove_exec_rule(prefix, false, ws_copy, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32004, err[0] ? err : "rule not found");
        return;
    }
    pico_coding_config_t cfg;
    pico_coding_config_load(ws_copy, NULL, &cfg);
    coding_exec_policy_set_rules(cfg.exec_rules, cfg.exec_rule_count);
    app_srv_handle_exec_policy_list(srv, id_node);
}

void
app_srv_handle_account_read(app_server_t* srv, const csilk_json_t* id_node)
{
    char prov[64] = {0};
    char model[128] = {0};
    pthread_mutex_lock(&srv->state_lock);
    snprintf(prov, sizeof(prov), "%s", srv->coding_cfg.provider);
    snprintf(model, sizeof(model), "%s", srv->coding_cfg.model);
    pthread_mutex_unlock(&srv->state_lock);

    const char* env_ai = getenv("AI_API_KEY");
    const char* env_oa = getenv("OPENAI_API_KEY");
    bool        env_auth = (env_ai && env_ai[0]) || (env_oa && env_oa[0]);

    char*         status_raw = pico_coding_auth_status_json();
    csilk_json_t* status_doc = status_raw ? csilk_json_parse(status_raw) : NULL;
    free(status_raw);

    bool has_stored = false;
    if (status_doc && csilk_json_is_object(status_doc)) {
        const csilk_json_t* cnt = csilk_json_get(status_doc, "count");
        if (cnt && csilk_json_as_int64(cnt, 0) > 0) {
            has_stored = true;
        }
    }

    csilk_json_t* acct = csilk_json_object();
    bool          authed = env_auth || has_stored;
    csilk_json_add_bool(acct, "authenticated", authed);
    csilk_json_add_string(acct, "authMode", has_stored ? "auth_json" : (env_auth ? "env" : "none"));
    csilk_json_add_string(acct, "provider", prov);
    csilk_json_add_string(acct, "model", model);
    if (status_doc && csilk_json_is_object(status_doc)) {
        csilk_json_add_object(acct, "storedAuth", status_doc);
    } else {
        csilk_json_free(status_doc);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "account", acct);
    csilk_json_add_bool(res, "requiresOpenaiAuth", false);
    app_srv_send_result_with_id(srv, id_node, res);
}

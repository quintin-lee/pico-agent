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
    csilk_json_add_bool(res, "turn_running", srv->turn_running);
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
        csilk_json_add_int(res, "context_tokens", (int64_t)eff_tok);
        csilk_json_add_int(res, "context_pct", ctx_pct);
    }
    csilk_json_add_object(res, "features", pico_asrv_build_features_json_locked(srv));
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
    csilk_json_add_array(res, "providers", pico_asrv_build_providers_json(cfg));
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
    csilk_json_t* feat_obj = pico_asrv_build_features_json_locked(srv);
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
    csilk_json_add_bool(res, "auto_continue", cfg_copy.auto_continue);
    csilk_json_add_int(res, "max_segments", cfg_copy.max_segments > 0 ? cfg_copy.max_segments : AI_CODING_DEFAULT_MAX_SEGMENTS);
    csilk_json_add_int(res, "task_timeout_sec", cfg_copy.task_timeout_sec > 0 ? cfg_copy.task_timeout_sec : 0);
    csilk_json_add_int(res, "task_token_budget", cfg_copy.task_token_budget > 0 ? cfg_copy.task_token_budget : 0);
    csilk_json_add_number(res, "task_cost_budget_usd", cfg_copy.task_cost_budget_usd > 0.0 ? cfg_copy.task_cost_budget_usd : 0.0);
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
    csilk_json_add_bool(v2_cfg, "auto_continue", cfg_copy.auto_continue);
    csilk_json_add_int(v2_cfg, "max_segments", cfg_copy.max_segments > 0 ? cfg_copy.max_segments : AI_CODING_DEFAULT_MAX_SEGMENTS);
    csilk_json_add_int(v2_cfg, "task_timeout_sec", cfg_copy.task_timeout_sec > 0 ? cfg_copy.task_timeout_sec : 0);
    csilk_json_add_int(v2_cfg, "task_token_budget", cfg_copy.task_token_budget > 0 ? cfg_copy.task_token_budget : 0);
    csilk_json_add_number(v2_cfg, "task_cost_budget_usd", cfg_copy.task_cost_budget_usd > 0.0 ? cfg_copy.task_cost_budget_usd : 0.0);
    csilk_json_add_bool(v2_cfg, "web_search", srv->enable_web_search);
    csilk_json_add_bool(v2_cfg, "tui_mouse_scroll", cfg_copy.tui_mouse_scroll);
    csilk_json_add_bool(v2_cfg, "tui_alt_screen", cfg_copy.has_tui_alt_screen ? cfg_copy.tui_alt_screen : true);
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_add_object(v2_cfg, "features", pico_asrv_build_features_json_locked(srv));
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

static bool
validate_auto_continue_dotted_edit(const char* key_path, const csilk_json_t* val, char* err_buf, size_t err_cap)
{
    if (!key_path || !val) {
        return true;
    }
    const char* leaf = key_path;
    if (strncmp(key_path, "profiles.", 9) == 0) {
        const char* dot = strchr(key_path + 9, '.');
        if (!dot || strchr(dot + 1, '.') != NULL) {
            return true;
        }
        leaf = dot + 1;
    } else if (strchr(key_path, '.') != NULL) {
        return true;
    }
    if (strcmp(leaf, "auto_continue") == 0 && !pico_cfg_validate_auto_continue_json(val)) {
        snprintf(err_buf, err_cap, "auto_continue: expected boolean");
        return false;
    }
    if (strcmp(leaf, "max_segments") == 0 && !pico_cfg_validate_max_segments_json(val)) {
        snprintf(err_buf, err_cap, "max_segments: expected integer 1..100");
        return false;
    }
    if (strcmp(leaf, "task_timeout_sec") == 0 && !pico_cfg_validate_task_timeout_sec_json(val)) {
        snprintf(err_buf, err_cap, "task_timeout_sec: expected integer 0..604800");
        return false;
    }
    if (strcmp(leaf, "task_token_budget") == 0 && !pico_cfg_validate_task_token_budget_json(val)) {
        snprintf(err_buf, err_cap, "task_token_budget: expected non-negative integer");
        return false;
    }
    if (strcmp(leaf, "task_cost_budget_usd") == 0 && !pico_cfg_validate_task_cost_budget_usd_json(val)) {
        snprintf(err_buf, err_cap, "task_cost_budget_usd: expected finite number >= 0");
        return false;
    }
    return true;
}

static bool
cfg_key_is_exec_sensitive(const char* key_path)
{
    if (!key_path) return false;
    const char* p = key_path;
    while (*p) {
        const char* dot = strchr(p, '.');
        size_t      len = dot ? (size_t)(dot - p) : strlen(p);
        if ((len == 5 && strncmp(p, "hooks", 5) == 0) ||
            (len >= 3 && strncmp(p, "mcp", 3) == 0) ||
            (len >= 3 && strncmp(p, "lsp", 3) == 0) ||
            (len == 10 && strncmp(p, "exec_rules", 10) == 0) ||
            (len >= 7 && strncmp(p, "sandbox", 7) == 0) ||
            (len >= 8 && strncmp(p, "approval", 8) == 0) ||
            (len >= 10 && strncmp(p, "web_search", 10) == 0)) {
            return true;
        }
        if (!dot) break;
        p = dot + 1;
    }
    return false;
}

static bool
cfg_check_requirements_for_srv(app_server_t* srv, const char* kp, const csilk_json_t* val, char* err, size_t err_cap)
{
    pico_config_requirements_t* reqs = (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
    if (!reqs) return true;
    if (pico_coding_requirements_load(reqs, srv->strict_config, err, err_cap) != 0) {
        free(reqs); return false;
    }
    bool ok = true;
    if (reqs->loaded && kp && val) {
        const char* leaf = strrchr(kp, '.');
        leaf = leaf ? leaf + 1 : kp;
        if ((strcmp(leaf, "sandbox_mode") == 0 || strcmp(leaf, "sandbox") == 0) && csilk_json_is_string(val) &&
            !pico_coding_requirements_allows_sandbox(reqs, ai_sandbox_mode_from_string(csilk_json_string_value(val)))) {
            snprintf(err, err_cap, "sandbox_mode disallowed by requirements"); ok = false;
        } else if ((strcmp(leaf, "approval_policy") == 0 || strcmp(leaf, "approval") == 0) && csilk_json_is_string(val) &&
                   !pico_coding_requirements_allows_approval(reqs, ai_approval_policy_from_string(csilk_json_string_value(val)))) {
            snprintf(err, err_cap, "approval_policy disallowed by requirements"); ok = false;
        } else if (strcmp(leaf, "web_search") == 0 && csilk_json_is_bool(val) &&
                   !pico_coding_requirements_allows_web_search(reqs, csilk_json_bool_value(val) ? "live" : "disabled")) {
            snprintf(err, err_cap, "web_search disallowed by requirements"); ok = false;
        } else if (strcmp(leaf, "sandbox_network_access") == 0 && csilk_json_is_bool(val) &&
                   !pico_coding_requirements_allows_sandbox_network(reqs, csilk_json_bool_value(val))) {
            snprintf(err, err_cap, "sandbox_network_access disallowed by requirements"); ok = false;
        }
    }
    free(reqs);
    return ok;
}

void
app_srv_handle_config_value_write(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char*         key_path = params ? csilk_json_get_string(params, "keyPath") : NULL;
    const csilk_json_t* val = params ? csilk_json_get(params, "value") : NULL;
    const char*         file_path = params ? csilk_json_get_string(params, "filePath") : NULL;
    const char*         exp_ver = params ? csilk_json_get_string(params, "expectedVersion") : NULL;
    const char*         ms = params ? csilk_json_get_string(params, "mergeStrategy") : NULL;
    bool                upsert = (ms && strcmp(ms, "upsert") == 0);
    if (!key_path || !key_path[0] || !val) {
        app_srv_send_error_with_id(srv, id_node, -32602, "keyPath and value are required");
        return;
    }
    if (srv->sandbox == AI_SANDBOX_READ_ONLY && cfg_key_is_exec_sensitive(key_path)) {
        app_srv_send_error_with_id(srv, id_node, -32003, "editing sensitive config is disallowed in read-only sandbox");
        return;
    }
    char verr[256] = {0};
    if (!cfg_check_requirements_for_srv(srv, key_path, val, verr, sizeof(verr))) {
        app_srv_send_error_with_id(srv, id_node, -32003, verr[0] ? verr : "disallowed by requirements");
        return;
    }
    if (!validate_auto_continue_dotted_edit(key_path, val, verr, sizeof(verr))) {
        app_srv_send_error_with_id(srv, id_node, -32602, verr);
        return;
    }
    char target[PATH_MAX];
    if (!pico_asrv_cfg_resolve_write_path(srv, file_path, target, sizeof(target))) {
        app_srv_send_error_with_id(srv, id_node, -32003, "invalid or disallowed config filePath");
        return;
    }
    csilk_json_t* raw = pico_cfg_read_json_file(target);
    csilk_json_t* doc = (raw && csilk_json_is_object(raw)) ? csilk_json_copy(raw) : csilk_json_object();
    csilk_json_free(raw);
    if (!doc) doc = csilk_json_object();
    char cur_ver[32];
    pico_asrv_cfg_compute_version_str(doc, cur_ver, sizeof(cur_ver));
    if (exp_ver && exp_ver[0] && strcmp(exp_ver, cur_ver) != 0) {
        csilk_json_free(doc);
        app_srv_send_error_with_id(srv, id_node, -32001, "config version conflict");
        return;
    }
    if (!pico_asrv_cfg_apply_dotted_edit_ex(doc, key_path, val, upsert) ||
        pico_cfg_write_json_file_atomic(target, doc) != 0) {
        csilk_json_free(doc);
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to write config value");
        return;
    }
    char new_ver[32];
    pico_asrv_cfg_compute_version_str(doc, new_ver, sizeof(new_ver));
    csilk_json_free(doc);
    pico_asrv_cfg_reload_into_srv(srv);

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
    if (!pico_asrv_cfg_resolve_write_path(srv, file_path, target, sizeof(target))) {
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
    pico_asrv_cfg_compute_version_str(doc, cur_ver, sizeof(cur_ver));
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
        const char*         ms = ed ? csilk_json_get_string(ed, "mergeStrategy") : NULL;
        bool                upsert = (ms && strcmp(ms, "upsert") == 0);
        char                verr[256] = {0};
        if (!kp || !kp[0] || !val ||
            (srv->sandbox == AI_SANDBOX_READ_ONLY && cfg_key_is_exec_sensitive(kp)) ||
            !cfg_check_requirements_for_srv(srv, kp, val, verr, sizeof(verr)) ||
            !validate_auto_continue_dotted_edit(kp, val, verr, sizeof(verr)) ||
            !pico_asrv_cfg_apply_dotted_edit_ex(doc, kp, val, upsert)) {
            csilk_json_free(doc);
            app_srv_send_error_with_id(srv, id_node, -32003, verr[0] ? verr : "invalid edit in batchWrite");
            return;
        }
    }
    if (pico_cfg_write_json_file_atomic(target, doc) != 0) {
        csilk_json_free(doc);
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to persist config batchWrite");
        return;
    }
    char new_ver[32];
    pico_asrv_cfg_compute_version_str(doc, new_ver, sizeof(new_ver));
    csilk_json_free(doc);
    pico_asrv_cfg_reload_into_srv(srv);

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
    pico_asrv_cfg_reload_into_srv(srv);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "reloaded", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

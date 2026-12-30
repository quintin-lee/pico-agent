#include "cli/app_server/host/thread_host_ext_priv.h"
#include "cli/app_server/host/thread_host_config_priv.h"
#include "cli/app_server/app_server_priv.h"
#include "cli/config/coding_config.h"
#include "cli/config/coding_config_priv.h"
#include "cli/config/coding_config_store_priv.h"
#include "cli/exec/coding_cli.h"
#include "application/ai/config_provider.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/lsp/coding_lsp.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void
th_load_cfg_for_ws(thread_host_t* h, const char* ws, pico_coding_config_t* out)
{
    memset(out, 0, sizeof(*out));
    pico_coding_config_load_opts_t lopts = {
        .strict = h->opts.strict_config,
        .ignore_user_config = h->opts.ignore_user_config,
        .ignore_rules = h->opts.ignore_rules,
    };
    char err[256] = {0};
    (void)pico_coding_config_load_ex(ws, h->opts.profile, &lopts, out, err, sizeof(err));
}

size_t
th_count_hooks(const ai_coding_hooks_t* hk)
{
    return hk->pre_tool_use_count + hk->post_tool_use_count + hk->stop_count +
           hk->pre_compact_count + hk->post_compact_count + hk->session_start_count +
           hk->session_end_count + hk->user_prompt_submit_count + hk->subagent_start_count +
           hk->subagent_stop_count + hk->permission_request_count + hk->notification_count +
           hk->elicitation_count;
}

static csilk_json_t*
build_features_json(const pico_coding_config_t* cfg)
{
    csilk_json_t* f = csilk_json_object();
    bool ws_on = cfg->has_web_search
                     ? cfg->web_search
                     : (cfg->web_search_mode[0] && strcmp(cfg->web_search_mode, "disabled") != 0);
    csilk_json_add_bool(f, "web_search", ws_on);
    csilk_json_add_bool(f, "hooks", cfg->has_hooks_enabled ? cfg->hooks_enabled : true);
    csilk_json_add_bool(f, "mcp_pool", cfg->has_mcp_pool ? cfg->mcp_pool : false);
    csilk_json_add_bool(f, "mcp_lazy_startup", cfg->has_mcp_lazy_startup ? cfg->mcp_lazy_startup : true);
    csilk_json_add_bool(f, "lsp", cfg->has_lsp_enabled ? cfg->lsp_enabled : false);
    csilk_json_add_bool(f, "auto_compact", cfg->auto_compact_pct >= 0);
    csilk_json_add_bool(f, "bell", cfg->has_bell ? cfg->bell : false);
    csilk_json_add_bool(f, "thinking", cfg->has_thinking ? cfg->enable_thinking : false);
    csilk_json_add_bool(f, "subagents", cfg->has_subagents_enabled ? cfg->subagents_enabled : true);
    csilk_json_add_bool(f, "memories", cfg->has_memories_enabled ? cfg->memories_enabled : true);
    return f;
}

static int
write_typed_config_key(bool is_ws, const char* ws, const char* key, const csilk_json_t* val, char* err_buf, size_t err_cap)
{
    char dir[PATH_MAX], cfg_path[PATH_MAX];
    if (coding_config_store_priv_resolve_target_path(
            is_ws, ws, dir, sizeof(dir), cfg_path, sizeof(cfg_path), err_buf, err_cap) != 0) {
        return -1;
    }
    csilk_json_t* doc = pico_cfg_read_json_file(cfg_path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        doc = csilk_json_object();
    }
    csilk_json_t* next = csilk_json_object();
    size_t n = csilk_json_object_size(doc);
    for (size_t i = 0; i < n; i++) {
        const char* k = csilk_json_object_key(doc, i);
        const csilk_json_t* v = csilk_json_object_val(doc, i);
        if (!k || !v || strcmp(k, key) == 0) continue;
        csilk_json_t* cp = csilk_json_copy(v);
        if (cp) csilk_json_add_object(next, k, cp);
    }
    csilk_json_free(doc);
    csilk_json_t* vcp = csilk_json_copy(val);
    if (!vcp) { csilk_json_free(next); return -1; }
    csilk_json_add_object(next, key, vcp);
    int rc = pico_cfg_write_json_file_atomic(cfg_path, next);
    csilk_json_free(next);
    if (rc != 0 && err_buf && err_cap > 0) snprintf(err_buf, err_cap, "failed to write config.json");
    return rc;
}

static csilk_json_t*
build_config_read_json(thread_host_t* h, const th_repo_target_t* t, bool has_proj)
{
    pico_coding_config_t* cfg = (pico_coding_config_t*)calloc(1, sizeof(*cfg));
    if (!cfg) return csilk_json_object();
    th_load_cfg_for_ws(h, t->cwd, cfg);

    char inst_paths[34][PATH_MAX];
    size_t inst_cnt = has_proj ? coding_discover_instruction_files(t->cwd, inst_paths, 34) : 0;
    csilk_json_t* inst_arr = csilk_json_array();
    for (size_t i = 0; i < inst_cnt; i++) {
        csilk_json_array_append(inst_arr, csilk_json_string_new(inst_paths[i]));
    }

    pico_config_requirements_t* reqs = (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
    csilk_json_t* req_json = NULL;
    if (reqs) {
        if (pico_coding_requirements_load(reqs, false, NULL, 0) == 0 && reqs->loaded) {
            req_json = pico_coding_requirements_to_json(reqs);
        }
        free(reqs);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "workspaceRoot", t->cwd);
    csilk_json_add_bool(res, "hasProject", has_proj);
    csilk_json_add_string(res, "profile", cfg->profile);
    csilk_json_add_string(res, "provider", cfg->provider);
    csilk_json_add_string(res, "model", cfg->model);
    csilk_json_add_string(res, "reasoningEffort", cfg->reasoning_effort[0] ? cfg->reasoning_effort : "auto");
    csilk_json_add_string(res, "serviceTier", cfg->service_tier[0] ? cfg->service_tier : "auto");
    csilk_json_add_string(res, "modelReasoningSummary", cfg->model_reasoning_summary[0] ? cfg->model_reasoning_summary : "auto");
    csilk_json_add_string(res, "personality", cfg->personality[0] ? cfg->personality : "pragmatic");
    csilk_json_add_string(res, "modelVerbosity", cfg->model_verbosity[0] ? cfg->model_verbosity : "default");
    csilk_json_add_string(res, "sandboxMode", ai_sandbox_mode_to_string(t->sandbox));
    csilk_json_add_string(res, "approvalPolicy", ai_approval_policy_to_string(t->approval));
    csilk_json_add_string(res, "sandboxBackend", app_srv_effective_sandbox_backend(t->sandbox));
    csilk_json_add_bool(res, "bwrapAvailable", coding_bwrap_available());
    csilk_json_add_bool(res, "landlockAvailable", coding_landlock_available());
    csilk_json_add_int(res, "landlockAbi", coding_landlock_abi_version());
    csilk_json_add_bool(res, "sandboxNetworkAccess", cfg->has_sandbox_network ? cfg->sandbox_network_access : false);
    csilk_json_add_string(res, "trustLevel", cfg->workspace_trust_level[0] ? cfg->workspace_trust_level : "unset");
    csilk_json_add_bool(res, "restricted", cfg->workspace_trust_restricted);
    csilk_json_add_bool(res, "webSearch", cfg->has_web_search ? cfg->web_search : false);
    csilk_json_add_int(res, "autoCompactPct", cfg->auto_compact_pct == 0 ? 80 : (cfg->auto_compact_pct < 0 ? 0 : cfg->auto_compact_pct));
    csilk_json_add_bool(res, "autoContinue", cfg->auto_continue);
    csilk_json_add_int(res, "maxSegments", cfg->max_segments > 0 ? cfg->max_segments : AI_CODING_DEFAULT_MAX_SEGMENTS);
    csilk_json_add_int(res, "taskTimeoutSec", cfg->task_timeout_sec > 0 ? cfg->task_timeout_sec : 0);
    csilk_json_add_int(res, "taskTokenBudget", cfg->task_token_budget > 0 ? cfg->task_token_budget : 0);
    csilk_json_add_number(res, "taskCostBudgetUsd", cfg->task_cost_budget_usd > 0.0 ? cfg->task_cost_budget_usd : 0.0);
    csilk_json_add_string(res, "subagentAutoMode", cfg->has_subagent_auto_mode ? cfg->subagent_auto_mode : "auto");
    csilk_json_add_object(res, "features", build_features_json(cfg));
    csilk_json_add_array(res, "instructionFiles", inst_arr);
    csilk_json_add_int(res, "hooksCount", (int64_t)th_count_hooks(&cfg->hooks));
    if (req_json) csilk_json_add_object(res, "requirements", req_json);
    else csilk_json_add_null(res, "requirements");

    csilk_json_t* layers = csilk_json_array();
    for (size_t i = 0; i < cfg->active_layer_count; i++) {
        csilk_json_t* l = csilk_json_object();
        csilk_json_add_string(l, "type", cfg->active_layer_types[i]);
        csilk_json_add_string(l, "path", cfg->active_layer_paths[i]);
        csilk_json_array_append(layers, l);
    }
    csilk_json_add_array(res, "layers", layers);
    free(cfg);
    return res;
}

void
th_handle_config_read(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err);
        return;
    }
    th_send_result(h, id_node, build_config_read_json(h, &t, has_proj));
}

void
th_handle_config_update(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* scope = params ? csilk_json_get_string(params, "scope") : NULL;
    const csilk_json_t* updates = params ? csilk_json_get_object(params, "updates") : NULL;
    if (!updates || !csilk_json_is_object(updates)) {
        th_send_error(h, id_node, -32602, "updates object is required");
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
    if (is_ws && (!has_proj || t.sandbox == AI_SANDBOX_READ_ONLY)) {
        th_send_error(h, id_node, -32003, "workspace config update requires writable registered project");
        return;
    }

    pico_config_requirements_t reqs;
    bool has_reqs = (pico_coding_requirements_load(&reqs, false, NULL, 0) == 0 && reqs.loaded);
    const csilk_json_t* sna = csilk_json_get(updates, "sandbox_network_access");
    if (sna && csilk_json_is_bool(sna) && has_reqs &&
        !pico_coding_requirements_allows_sandbox_network(&reqs, csilk_json_bool_value(sna))) {
        th_send_error(h, id_node, -32003, "sandbox_network_access=true disallowed by requirements");
        return;
    }

    const char* ws_arg = is_ws ? t.proj_path : NULL;
    size_t un = csilk_json_object_size(updates);
    for (size_t i = 0; i < un; i++) {
        const char* k = csilk_json_object_key(updates, i);
        const csilk_json_t* v = csilk_json_object_val(updates, i);
        if (!k || !v) continue;
        if (strcmp(k, "personality") == 0) {
            const char* s = csilk_json_is_string(v) ? csilk_json_string_value(v) : NULL;
            if (!s || (strcasecmp(s, "pragmatic") != 0 && strcasecmp(s, "friendly") != 0 && strcasecmp(s, "terse") != 0)) {
                th_send_error(h, id_node, -32602, "personality must be pragmatic, friendly, or terse");
                return;
            }
            (void)pico_coding_config_set_key(k, s, is_ws, ws_arg, err, sizeof(err));
        } else if (strcmp(k, "model_verbosity") == 0) {
            const char* s = csilk_json_is_string(v) ? csilk_json_string_value(v) : NULL;
            if (!s || (strcmp(s, "default") != 0 && strcmp(s, "low") != 0 && strcmp(s, "medium") != 0 && strcmp(s, "high") != 0)) {
                th_send_error(h, id_node, -32602, "invalid model_verbosity");
                return;
            }
            (void)pico_coding_config_set_key(k, s, is_ws, ws_arg, err, sizeof(err));
        } else if (strcmp(k, "subagent_auto_mode") == 0) {
            const char* s = csilk_json_is_string(v) ? csilk_json_string_value(v) : NULL;
            if (!s || pico_coding_config_set_subagent_auto_mode(s, is_ws, ws_arg, err, sizeof(err)) != 0) {
                th_send_error(h, id_node, -32602, err[0] ? err : "invalid subagent_auto_mode");
                return;
            }
        } else if (strcmp(k, "model") == 0 || strcmp(k, "provider") == 0 ||
                   strcmp(k, "reasoning_effort") == 0 || strcmp(k, "service_tier") == 0 ||
                   strcmp(k, "model_reasoning_summary") == 0) {
            if (!csilk_json_is_string(v)) { th_send_error(h, id_node, -32602, "expected string value"); return; }
            (void)pico_coding_config_set_key(k, csilk_json_string_value(v), is_ws, ws_arg, err, sizeof(err));
        } else if (strcmp(k, "sandbox_network_access") == 0 || strcmp(k, "auto_continue") == 0) {
            if (!csilk_json_is_bool(v)) { th_send_error(h, id_node, -32602, "expected boolean value"); return; }
            if (write_typed_config_key(is_ws, ws_arg, k, v, err, sizeof(err)) != 0) {
                th_send_error(h, id_node, -32000, err); return;
            }
        } else if (strcmp(k, "auto_compact_pct") == 0 || strcmp(k, "max_segments") == 0 ||
                   strcmp(k, "task_timeout_sec") == 0 || strcmp(k, "task_token_budget") == 0) {
            if (!csilk_json_is_number(v)) { th_send_error(h, id_node, -32602, "expected integer value"); return; }
            int64_t iv = (int64_t)csilk_json_number_value(v);
            if (strcmp(k, "auto_compact_pct") == 0 && !(iv == -1 || iv == 0 || (iv >= 10 && iv <= 99))) {
                th_send_error(h, id_node, -32602, "auto_compact_pct must be -1, 0, or 10..99"); return;
            }
            if (strcmp(k, "max_segments") == 0 && (iv < 1 || iv > 100)) {
                th_send_error(h, id_node, -32602, "max_segments must be 1..100"); return;
            }
            if (write_typed_config_key(is_ws, ws_arg, k, v, err, sizeof(err)) != 0) {
                th_send_error(h, id_node, -32000, err); return;
            }
        } else if (strcmp(k, "task_cost_budget_usd") == 0) {
            double dv = csilk_json_is_number(v) ? csilk_json_number_value(v) : -1.0;
            if (!isfinite(dv) || dv < 0.0) { th_send_error(h, id_node, -32602, "invalid task_cost_budget_usd"); return; }
            if (write_typed_config_key(is_ws, ws_arg, k, v, err, sizeof(err)) != 0) {
                th_send_error(h, id_node, -32000, err); return;
            }
        } else {
            th_send_error(h, id_node, -32602, "unsupported config key");
            return;
        }
    }
    th_send_result(h, id_node, build_config_read_json(h, &t, has_proj));
}

void
th_handle_config_trust(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const csilk_json_t* tn = params ? csilk_json_get(params, "trusted") : NULL;
    if (!tn || !csilk_json_is_bool(tn) || !csilk_json_get_string(params, "projectId")) {
        th_send_error(h, id_node, -32602, "projectId and trusted (boolean) are required");
        return;
    }
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32004, err);
        return;
    }
    bool trusted = csilk_json_bool_value(tn);
    if (pico_coding_config_set_trust(t.proj_path, trusted, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32000, err[0] ? err : "failed to update trust");
        return;
    }
    pico_coding_config_t* cfg = (pico_coding_config_t*)calloc(1, sizeof(*cfg));
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    if (cfg) {
        th_load_cfg_for_ws(h, t.proj_path, cfg);
        csilk_json_add_string(res, "trustLevel", cfg->workspace_trust_level[0] ? cfg->workspace_trust_level : "unset");
        csilk_json_add_bool(res, "restricted", cfg->workspace_trust_restricted);
        free(cfg);
    }
    th_send_result(h, id_node, res);
}

void
th_handle_features_update(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    const csilk_json_t* en = params ? csilk_json_get(params, "enabled") : NULL;
    const char* scope = params ? csilk_json_get_string(params, "scope") : NULL;
    if (!name || !name[0] || !en || !csilk_json_is_bool(en)) {
        th_send_error(h, id_node, -32602, "name and enabled (boolean) are required");
        return;
    }
    bool enabled = csilk_json_bool_value(en);
    bool is_ws = (scope && strcmp(scope, "workspace") == 0);
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err);
        return;
    }
    if (is_ws && (!has_proj || t.sandbox == AI_SANDBOX_READ_ONLY)) {
        th_send_error(h, id_node, -32003, "workspace feature update requires writable registered project");
        return;
    }
    if (strcmp(name, "web_search") == 0 && enabled) {
        pico_config_requirements_t reqs;
        if (pico_coding_requirements_load(&reqs, h->opts.strict_config, err, sizeof(err)) != 0 ||
            (reqs.loaded && !pico_coding_requirements_allows_web_search(&reqs, "live"))) {
            th_send_error(h, id_node, -32003, err[0] ? err : "web_search disallowed by requirements");
            return;
        }
    }
    if (pico_coding_config_set_feature(name, enabled, is_ws, is_ws ? t.proj_path : NULL, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32602, err[0] ? err : "unknown feature");
        return;
    }
    pico_coding_config_t* cfg = (pico_coding_config_t*)calloc(1, sizeof(*cfg));
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    if (cfg) {
        th_load_cfg_for_ws(h, t.cwd, cfg);
        csilk_json_add_object(res, "features", build_features_json(cfg));
        free(cfg);
    }
    th_send_result(h, id_node, res);
}


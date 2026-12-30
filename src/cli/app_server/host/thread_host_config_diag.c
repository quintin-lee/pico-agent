/**
 * @file thread_host_config_diag.c
 * @brief hooks / models listing and doctor diagnostics handlers split out of
 *        thread_host_config.c (file-size split). Config read/update/trust and
 *        features remain in the parent TU.
 */
#include "cli/app_server/host/thread_host_ext_priv.h"
#include "cli/app_server/host/thread_host_config_priv.h"
#include "cli/app_server/app_server_priv.h"
#include "cli/config/coding_config.h"
#include "cli/exec/coding_cli.h"
#include "application/ai/config_provider.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/hooks/coding_plugin_hooks.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static csilk_json_t*
str_arr_slice(const char items[AI_MAX_HOOK_CMDS][512], size_t cnt)
{
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) csilk_json_array_append(arr, csilk_json_string_new(items[i]));
    return arr;
}

static csilk_json_t*
matcher_arr_slice(const char items[AI_MAX_HOOK_CMDS][128], size_t cnt)
{
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) csilk_json_array_append(arr, csilk_json_string_new(items[i]));
    return arr;
}

void
th_handle_hooks_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err);
        return;
    }
    pico_coding_config_t* cfg = (pico_coding_config_t*)calloc(1, sizeof(*cfg));
    if (!cfg) { th_send_error(h, id_node, -32000, "out of memory"); return; }
    th_load_cfg_for_ws(h, t.cwd, cfg);
    const ai_coding_hooks_t* hk = &cfg->hooks;
    csilk_json_t* ev = csilk_json_object();
    csilk_json_add_array(ev, "pre_tool_use", str_arr_slice(hk->pre_tool_use, hk->pre_tool_use_count));
    csilk_json_add_array(ev, "pre_tool_matchers", matcher_arr_slice(hk->pre_tool_matchers, hk->pre_tool_use_count));
    csilk_json_add_array(ev, "post_tool_use", str_arr_slice(hk->post_tool_use, hk->post_tool_use_count));
    csilk_json_add_array(ev, "post_tool_matchers", matcher_arr_slice(hk->post_tool_matchers, hk->post_tool_use_count));
    csilk_json_add_array(ev, "stop", str_arr_slice(hk->stop, hk->stop_count));
    csilk_json_add_array(ev, "pre_compact", str_arr_slice(hk->pre_compact, hk->pre_compact_count));
    csilk_json_add_array(ev, "post_compact", str_arr_slice(hk->post_compact, hk->post_compact_count));
    csilk_json_add_array(ev, "session_start", str_arr_slice(hk->session_start, hk->session_start_count));
    csilk_json_add_array(ev, "session_end", str_arr_slice(hk->session_end, hk->session_end_count));
    csilk_json_add_array(ev, "user_prompt_submit", str_arr_slice(hk->user_prompt_submit, hk->user_prompt_submit_count));
    csilk_json_add_array(ev, "subagent_start", str_arr_slice(hk->subagent_start, hk->subagent_start_count));
    csilk_json_add_array(ev, "subagent_start_matchers", matcher_arr_slice(hk->subagent_start_matchers, hk->subagent_start_count));
    csilk_json_add_array(ev, "subagent_stop", str_arr_slice(hk->subagent_stop, hk->subagent_stop_count));
    csilk_json_add_array(ev, "subagent_stop_matchers", matcher_arr_slice(hk->subagent_stop_matchers, hk->subagent_stop_count));
    csilk_json_add_array(ev, "permission_request", str_arr_slice(hk->permission_request, hk->permission_request_count));
    csilk_json_add_array(ev, "permission_request_matchers", matcher_arr_slice(hk->permission_request_matchers, hk->permission_request_count));
    csilk_json_add_array(ev, "notification", str_arr_slice(hk->notification, hk->notification_count));
    csilk_json_add_array(ev, "notification_matchers", matcher_arr_slice(hk->notification_matchers, hk->notification_count));
    csilk_json_add_array(ev, "elicitation", str_arr_slice(hk->elicitation, hk->elicitation_count));
    csilk_json_add_array(ev, "elicitation_matchers", matcher_arr_slice(hk->elicitation_matchers, hk->elicitation_count));
    csilk_json_t* plugin_hooks = csilk_json_array();
    coding_plugin_hook_status_t* psts = NULL;
    size_t psts_n = 0;
    (void)coding_plugin_hook_discover(h->pico_home, &psts, &psts_n);
    for (size_t i = 0; i < psts_n; i++) {
        if (psts[i].trusted) continue;
        csilk_json_t* warning = csilk_json_object();
        csilk_json_add_string(warning, "pluginId", psts[i].plugin_id);
        csilk_json_add_int(warning, "hookCount", (int64_t)psts[i].hook_count);
        csilk_json_add_string(warning, "hookEvents", psts[i].events);
        csilk_json_add_string(warning, "hookHash", psts[i].hash);
        csilk_json_add_bool(warning, "trusted", false);
        csilk_json_array_append(plugin_hooks, warning);
    }
    coding_plugin_hook_status_list_free(psts, psts_n);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "enabled", cfg->has_hooks_enabled ? cfg->hooks_enabled : true);
    csilk_json_add_int(res, "totalCount", (int64_t)th_count_hooks(hk));
    csilk_json_add_object(res, "events", ev);
    csilk_json_add_array(res, "untrustedPlugins", plugin_hooks);
    free(cfg);
    th_send_result(h, id_node, res);
}

void
th_handle_models_list(thread_host_t* h, const csilk_json_t* id_node)
{
    ai_config_t* cfg = ai_config_acquire();
    csilk_json_t* providers = csilk_json_array();
    csilk_json_t* models = csilk_json_array();
    if (cfg && cfg->providers) {
        for (int i = 0; i < cfg->provider_count; i++) {
            const ai_provider_t* p = &cfg->providers[i];
            csilk_json_t* po = csilk_json_object();
            csilk_json_add_string(po, "providerId", p->id);
            csilk_json_add_string(po, "providerName", p->name[0] ? p->name : p->id);
            csilk_json_t* pm = csilk_json_array();
            for (int j = 0; j < p->model_count; j++) {
                if (!p->models[j] || !p->models[j][0]) continue;
                csilk_json_array_append(pm, csilk_json_string_new(p->models[j]));
                csilk_json_t* mi = csilk_json_object();
                csilk_json_add_string(mi, "provider", p->id);
                csilk_json_add_string(mi, "model", p->models[j]);
                csilk_json_add_int(mi, "contextWindow", coding_compact_model_context_window(p->models[j]));
                csilk_json_array_append(models, mi);
            }
            csilk_json_add_array(po, "models", pm);
            csilk_json_array_append(providers, po);
        }
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "defaultProvider", cfg ? cfg->default_provider : "");
    csilk_json_add_string(res, "defaultModel", cfg ? cfg->default_model : "");
    csilk_json_add_array(res, "providers", providers);
    csilk_json_add_array(res, "models", models);
    if (cfg) ai_config_release(cfg);
    th_send_result(h, id_node, res);
}

void
th_handle_doctor_run(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    bool has_proj = false;
    char err[256] = {0};
    if (!th_resolve_optional_ws(h, params, &t, &has_proj, err, sizeof(err))) {
        th_send_error(h, id_node, -32602, err);
        return;
    }
    pico_coding_config_t* cfg = (pico_coding_config_t*)calloc(1, sizeof(*cfg));
    if (!cfg) { th_send_error(h, id_node, -32000, "out of memory"); return; }
    th_load_cfg_for_ws(h, t.cwd, cfg);

    char peff[64] = {0}, meff[128] = {0}, pwarn[256] = {0};
    bool prov_ready = pico_cli_check_provider_ready(
        cfg->provider[0] ? cfg->provider : NULL, peff, sizeof(peff), meff, sizeof(meff), pwarn, sizeof(pwarn));
    char inst_paths[34][PATH_MAX];
    size_t inst_cnt = has_proj ? coding_discover_instruction_files(t.cwd, inst_paths, 34) : 0;
    coding_skill_meta_t skills[CODING_SKILL_DISCOVER_MAX];
    size_t skill_cnt = coding_skills_discover(has_proj ? t.cwd : NULL, skills, CODING_SKILL_DISCOVER_MAX);
    coding_prompt_meta_t prompts[64];
    size_t prompt_cnt = coding_prompts_discover(has_proj ? t.cwd : NULL, prompts, 64);
    coding_local_mcp_server_info_t mcps[32];
    size_t mcp_cnt = coding_local_mcp_list_servers(t.cwd, mcps, 32);
    coding_subagent_def_t sa_defs[32];
    size_t sa_cnt = coding_subagent_discover_defs(t.cwd, sa_defs, 32);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", prov_ready);
    csilk_json_add_string(res, "workspaceRoot", t.cwd);
    csilk_json_add_bool(res, "providerReady", prov_ready);
    csilk_json_add_string(res, "provider", peff);
    csilk_json_add_string(res, "model", meff);
    csilk_json_add_string(res, "providerWarning", pwarn);
    csilk_json_add_bool(res, "bwrapAvailable", coding_bwrap_available());
    csilk_json_add_bool(res, "landlockAvailable", coding_landlock_available());
    csilk_json_add_int(res, "landlockAbi", coding_landlock_abi_version());
    csilk_json_add_string(res, "sandboxBackend", app_srv_effective_sandbox_backend(t.sandbox));
    csilk_json_add_int(res, "contextWindow", coding_compact_resolve_context_window_for_model(cfg->context_window, cfg->model[0] ? cfg->model : meff));
    csilk_json_add_string(res, "trustLevel", cfg->workspace_trust_level[0] ? cfg->workspace_trust_level : "unset");
    csilk_json_add_bool(res, "restricted", cfg->workspace_trust_restricted);
    csilk_json_add_bool(res, "sandboxNetworkAccess", cfg->has_sandbox_network ? cfg->sandbox_network_access : false);
    csilk_json_add_int(res, "instructionFiles", (int64_t)inst_cnt);
    csilk_json_add_int(res, "skills", (int64_t)skill_cnt);
    csilk_json_add_int(res, "prompts", (int64_t)prompt_cnt);
    csilk_json_add_int(res, "mcpServers", (int64_t)mcp_cnt);
    csilk_json_add_int(res, "subagentDefs", (int64_t)sa_cnt);
    csilk_json_add_int(res, "execPolicyRules", (int64_t)cfg->exec_rule_count);
    csilk_json_add_int(res, "hooks", (int64_t)th_count_hooks(&cfg->hooks));
    free(cfg);
    th_send_result(h, id_node, res);
}

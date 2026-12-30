#include "cli/app_server/app_server_priv.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"

#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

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
    coding_hooks_set_with_plugins(&srv->coding_cfg.hooks);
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
    coding_skill_meta_t skills[CODING_SKILL_DISCOVER_MAX];
    size_t skill_cnt = coding_skills_discover(ws, skills, CODING_SKILL_DISCOVER_MAX);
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

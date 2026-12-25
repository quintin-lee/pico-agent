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
#include "services/ai/coding/lsp/coding_lsp.h"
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
csilk_json_t*
pico_asrv_build_providers_json(ai_config_t* cfg)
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
csilk_json_t*
pico_asrv_build_features_json_locked(const app_server_t* srv)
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
app_srv_handle_features_list(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t* f = pico_asrv_build_features_json_locked(srv);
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
    if (strcmp(name, "web_search") == 0) {
        pico_config_requirements_t reqs;
        char                       rerr[256] = {0};
        if (pico_coding_requirements_load(&reqs, srv->strict_config, rerr, sizeof(rerr)) != 0 ||
            (reqs.loaded && !pico_coding_requirements_allows_web_search(&reqs, enabled ? "live" : "disabled"))) {
            app_srv_send_error_with_id(srv, id_node, -32003, rerr[0] ? rerr : "web_search disallowed by requirements");
            return;
        }
    }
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
    } else if (strcmp(name, "lsp") == 0) {
        coding_lsp_set_enabled(enabled);
        srv->coding_cfg.has_lsp_enabled = true;
        srv->coding_cfg.lsp_enabled = enabled;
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
    csilk_json_t* f = pico_asrv_build_features_json_locked(srv);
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
    csilk_json_add_bool(res, "bwrap_unshare_ipc", coding_bwrap_unshare_ipc_available());
    csilk_json_add_bool(res, "bwrap_cap_drop", coding_bwrap_cap_drop_available());
    int ll_abi = coding_landlock_abi_version();
    csilk_json_add_bool(res, "landlock_available", coding_landlock_available());
    csilk_json_add_int(res, "landlock_abi", ll_abi);
    csilk_json_add_bool(res, "landlock_net_supported", ll_abi >= 4);
    csilk_json_add_bool(res, "landlock_scope_supported", ll_abi >= 6);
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
    csilk_json_add_array(res, "providers", pico_asrv_build_providers_json(cfg));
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
    if (srv->sandbox == AI_SANDBOX_READ_ONLY) {
        app_srv_send_error_with_id(srv, id_node, -32003, "modifying exec_policy is disallowed in read-only sandbox");
        return;
    }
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
    if (srv->sandbox == AI_SANDBOX_READ_ONLY) {
        app_srv_send_error_with_id(srv, id_node, -32003, "modifying exec_policy is disallowed in read-only sandbox");
        return;
    }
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
        const csilk_json_t* provs = csilk_json_get_array(status_doc, "providers");
        if (provs && csilk_json_array_size(provs) > 0) {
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

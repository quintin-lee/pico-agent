/* coding_config_requirements_eval.c — requirements allow/clamp/enforce/JSON.
 * Split out of coding_config_requirements.c. */

#include "cli/config/coding_config_requirements_priv.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

static const char*
exec_rule_action_to_str(ai_exec_rule_action_t act)
{
    switch (act) {
    case AI_EXEC_RULE_ALLOW:
        return "allow";
    case AI_EXEC_RULE_PROMPT:
        return "prompt";
    case AI_EXEC_RULE_FORBID:
        return "forbid";
    default:
        return "none";
    }
}

bool
pico_coding_requirements_allows_sandbox(const pico_config_requirements_t* req,
                                        ai_sandbox_mode_t                 mode)
{
    if (!req || !req->loaded || !req->has_allowed_sandbox_modes) {
        return true;
    }
    int idx = (int)mode;
    if (idx < 0 || idx > 2) {
        return false;
    }
    return req->allowed_sandbox[idx];
}

bool
pico_coding_requirements_allows_approval(const pico_config_requirements_t* req,
                                         ai_approval_policy_t              pol)
{
    if (!req || !req->loaded || !req->has_allowed_approval_policies) {
        return true;
    }
    int idx = (int)pol;
    if (idx < 0 || idx > 3) {
        return false;
    }
    return req->allowed_approval[idx];
}

bool
pico_coding_requirements_allows_web_search(const pico_config_requirements_t* req,
                                           const char*                       mode)
{
    if (!req || !req->loaded || !req->has_allowed_web_search_modes) {
        return true;
    }
    if (!mode || !mode[0] || strcasecmp(mode, "disabled") == 0 || strcasecmp(mode, "off") == 0) {
        return req->allow_web_disabled;
    }
    if (strcasecmp(mode, "cached") == 0) {
        return req->allow_web_cached;
    }
    if (strcasecmp(mode, "live") == 0) {
        return req->allow_web_live;
    }
    return false;
}

bool
pico_coding_requirements_allows_sandbox_network(const pico_config_requirements_t* req,
                                                bool                              allow_net)
{
    if (!req || !req->loaded || !req->has_allow_sandbox_network) {
        return true;
    }
    if (!allow_net) {
        return true;
    }
    return req->allow_sandbox_network;
}

ai_sandbox_mode_t
pico_coding_requirements_clamp_sandbox(const pico_config_requirements_t* req,
                                       ai_sandbox_mode_t                 requested,
                                       bool*                             out_clamped)
{
    if (out_clamped) {
        *out_clamped = false;
    }
    if (!req || !req->loaded || !req->has_allowed_sandbox_modes ||
        pico_coding_requirements_allows_sandbox(req, requested)) {
        return requested;
    }
    if (out_clamped) {
        *out_clamped = true;
    }
    int r = (int)requested;
    if (r < 0) r = 0;
    if (r > 2) r = 2;
    for (int i = r - 1; i >= 0; i--) {
        if (req->allowed_sandbox[i]) {
            return (ai_sandbox_mode_t)i;
        }
    }
    for (int i = 0; i <= 2; i++) {
        if (req->allowed_sandbox[i]) {
            return (ai_sandbox_mode_t)i;
        }
    }
    return AI_SANDBOX_READ_ONLY;
}

ai_approval_policy_t
pico_coding_requirements_clamp_approval(const pico_config_requirements_t* req,
                                        ai_approval_policy_t              requested,
                                        bool*                             out_clamped)
{
    if (out_clamped) {
        *out_clamped = false;
    }
    if (!req || !req->loaded || !req->has_allowed_approval_policies ||
        pico_coding_requirements_allows_approval(req, requested)) {
        return requested;
    }
    if (out_clamped) {
        *out_clamped = true;
    }
    int r = (int)requested;
    if (r < 0) r = 0;
    if (r > 3) r = 3;
    for (int i = r - 1; i >= 0; i--) {
        if (req->allowed_approval[i]) {
            return (ai_approval_policy_t)i;
        }
    }
    for (int i = 0; i <= 3; i++) {
        if (req->allowed_approval[i]) {
            return (ai_approval_policy_t)i;
        }
    }
    return AI_APPROVAL_UNTRUSTED;
}

static int
web_mode_rank(const char* mode)
{
    if (!mode || !mode[0] || strcasecmp(mode, "disabled") == 0 || strcasecmp(mode, "off") == 0) {
        return 0;
    }
    if (strcasecmp(mode, "cached") == 0) {
        return 1;
    }
    return 2;
}

void
pico_coding_requirements_clamp_web_search(const pico_config_requirements_t* req,
                                          const char*                       requested,
                                          char*                             out_mode,
                                          size_t                            cap,
                                          bool*                             out_clamped)
{
    if (out_clamped) {
        *out_clamped = false;
    }
    if (!out_mode || cap == 0) {
        return;
    }
    const char* eff = (requested && requested[0]) ? requested : "disabled";
    if (!req || !req->loaded || !req->has_allowed_web_search_modes ||
        pico_coding_requirements_allows_web_search(req, eff)) {
        snprintf(out_mode, cap, "%s", eff);
        return;
    }
    if (out_clamped) {
        *out_clamped = true;
    }
    int         r = web_mode_rank(eff);
    const char* names[3] = {"disabled", "cached", "live"};
    bool        allow[3] = {req->allow_web_disabled, req->allow_web_cached, req->allow_web_live};
    for (int i = r - 1; i >= 0; i--) {
        if (allow[i]) {
            snprintf(out_mode, cap, "%s", names[i]);
            return;
        }
    }
    for (int i = 0; i < 3; i++) {
        if (allow[i]) {
            snprintf(out_mode, cap, "%s", names[i]);
            return;
        }
    }
    snprintf(out_mode, cap, "disabled");
}

static void
req_append_layer(pico_coding_config_t* cfg, const char* type, const char* path)
{
    if (!cfg || !path || !path[0]) {
        return;
    }
    for (size_t i = 0; i < cfg->active_layer_count; i++) {
        if (strcmp(cfg->active_layer_paths[i], path) == 0) {
            return;
        }
    }
    if (cfg->active_layer_count < AI_MAX_CFG_LAYERS) {
        size_t idx = cfg->active_layer_count++;
        snprintf(cfg->active_layer_types[idx],
                 sizeof(cfg->active_layer_types[idx]),
                 "%s",
                 type ? type : "requirements");
        snprintf(cfg->active_layer_paths[idx],
                 sizeof(cfg->active_layer_paths[idx]),
                 "%s",
                 path);
    }
}

int
pico_coding_requirements_enforce_config(const pico_config_requirements_t* req,
                                        pico_coding_config_t*             cfg,
                                        bool                              reject_violations,
                                        char*                             err_buf,
                                        size_t                            err_cap)
{
    if (!req || !req->loaded || !cfg) {
        return 0;
    }
    cfg->requirements_enforced = true;
    snprintf(cfg->requirements_path, sizeof(cfg->requirements_path), "%s", req->source_path);
    req_append_layer(cfg, "requirements", req->source_path);

    /* Sandbox */
    ai_sandbox_mode_t eff_sb = cfg->has_sandbox ? cfg->sandbox : AI_SANDBOX_WORKSPACE_WRITE;
    if (!pico_coding_requirements_allows_sandbox(req, eff_sb)) {
        if (reject_violations && cfg->has_sandbox) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf,
                         err_cap,
                         "sandbox_mode '%s' is disallowed by requirements (%s)",
                         ai_sandbox_mode_to_string(eff_sb),
                         req->source_path);
            }
            return -1;
        }
        bool clamped = false;
        cfg->sandbox = pico_coding_requirements_clamp_sandbox(req, eff_sb, &clamped);
        cfg->has_sandbox = true;
        if (clamped) {
            cfg->origin_sandbox = PICO_CFG_ORIGIN_REQUIREMENTS;
        }
    }

    /* Approval */
    ai_approval_policy_t eff_ap = cfg->has_approval ? cfg->approval : AI_APPROVAL_ON_REQUEST;
    if (!pico_coding_requirements_allows_approval(req, eff_ap)) {
        if (reject_violations && cfg->has_approval) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf,
                         err_cap,
                         "approval_policy '%s' is disallowed by requirements (%s)",
                         ai_approval_policy_to_string(eff_ap),
                         req->source_path);
            }
            return -1;
        }
        bool clamped = false;
        cfg->approval = pico_coding_requirements_clamp_approval(req, eff_ap, &clamped);
        cfg->has_approval = true;
        if (clamped) {
            cfg->origin_approval = PICO_CFG_ORIGIN_REQUIREMENTS;
        }
    }

    /* Web search */
    const char* eff_ws = cfg->web_search_mode[0]
                             ? cfg->web_search_mode
                             : ((cfg->has_web_search && cfg->web_search) ? "live" : "disabled");
    if (!pico_coding_requirements_allows_web_search(req, eff_ws)) {
        if (reject_violations && (cfg->has_web_search || cfg->web_search_mode[0])) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf,
                         err_cap,
                         "web_search mode '%s' is disallowed by requirements (%s)",
                         eff_ws,
                         req->source_path);
            }
            return -1;
        }
        char next_ws[16] = {0};
        bool clamped = false;
        pico_coding_requirements_clamp_web_search(req, eff_ws, next_ws, sizeof(next_ws), &clamped);
        snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "%s", next_ws);
        cfg->has_web_search = true;
        cfg->web_search = (strcmp(next_ws, "disabled") != 0);
        if (clamped) {
            cfg->origin_web_search = PICO_CFG_ORIGIN_REQUIREMENTS;
        }
    }

    /* Sandbox network */
    bool eff_net = cfg->has_sandbox_network ? cfg->sandbox_network_access : false;
    if (!pico_coding_requirements_allows_sandbox_network(req, eff_net)) {
        if (reject_violations && cfg->has_sandbox_network) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf,
                         err_cap,
                         "sandbox_network_access=true is disallowed by requirements (%s)",
                         req->source_path);
            }
            return -1;
        }
        cfg->has_sandbox_network = true;
        cfg->sandbox_network_access = false;
        cfg->origin_sandbox_network = PICO_CFG_ORIGIN_REQUIREMENTS;
    }

    /* Mandatory exec rules always win (even under --ignore-rules) */
    for (size_t i = 0; i < req->rule_count; i++) {
        coding_config_requirements_priv_add_or_replace_rule(cfg->exec_rules,
                                                            &cfg->exec_rule_count,
                                                            req->rules[i].prefix,
                                                            req->rules[i].action,
                                                            req->rules[i].justification);
    }

    return 0;
}

csilk_json_t*
pico_coding_requirements_to_json(const pico_config_requirements_t* req)
{
    if (!req || !req->loaded) {
        return NULL;
    }
    csilk_json_t* o = csilk_json_object();
    if (!o) {
        return NULL;
    }
    csilk_json_add_string(o, "sourcePath", req->source_path);
    if (req->has_allowed_approval_policies) {
        csilk_json_t* arr = csilk_json_array();
        for (int i = 0; i < 4; i++) {
            if (req->allowed_approval[i]) {
                csilk_json_array_append(
                    arr, csilk_json_string_new(ai_approval_policy_to_string((ai_approval_policy_t)i)));
            }
        }
        csilk_json_add_array(o, "allowedApprovalPolicies", arr);
    }
    if (req->has_allowed_sandbox_modes) {
        csilk_json_t* arr = csilk_json_array();
        for (int i = 0; i < 3; i++) {
            if (req->allowed_sandbox[i]) {
                csilk_json_array_append(
                    arr, csilk_json_string_new(ai_sandbox_mode_to_string((ai_sandbox_mode_t)i)));
            }
        }
        csilk_json_add_array(o, "allowedSandboxModes", arr);
    }
    if (req->has_allowed_web_search_modes) {
        csilk_json_t* arr = csilk_json_array();
        if (req->allow_web_disabled) {
            csilk_json_array_append(arr, csilk_json_string_new("disabled"));
        }
        if (req->allow_web_cached) {
            csilk_json_array_append(arr, csilk_json_string_new("cached"));
        }
        if (req->allow_web_live) {
            csilk_json_array_append(arr, csilk_json_string_new("live"));
        }
        csilk_json_add_array(o, "allowedWebSearchModes", arr);
    }
    if (req->has_allow_sandbox_network) {
        csilk_json_add_bool(o, "allowSandboxNetwork", req->allow_sandbox_network);
    }
    if (req->enforce_residency[0]) {
        csilk_json_add_string(o, "enforceResidency", req->enforce_residency);
    }
    if (req->rule_count > 0) {
        csilk_json_t* rarr = csilk_json_array();
        for (size_t i = 0; i < req->rule_count; i++) {
            csilk_json_t* ro = csilk_json_object();
            csilk_json_add_string(ro, "prefix", req->rules[i].prefix);
            csilk_json_add_string(ro, "action", exec_rule_action_to_str(req->rules[i].action));
            if (req->rules[i].justification[0]) {
                csilk_json_add_string(ro, "justification", req->rules[i].justification);
            }
            csilk_json_array_append(rarr, ro);
        }
        csilk_json_add_array(o, "rules", rarr);
    }
    return o;
}

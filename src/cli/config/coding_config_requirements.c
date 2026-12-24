#include "cli/config/coding_config_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

const char*
pico_cfg_origin_to_string(pico_cfg_origin_t origin)
{
    switch (origin) {
    case PICO_CFG_ORIGIN_USER:
        return "user";
    case PICO_CFG_ORIGIN_WORKSPACE:
        return "workspace";
    case PICO_CFG_ORIGIN_PROFILE:
        return "profile";
    case PICO_CFG_ORIGIN_CLI:
        return "cli";
    case PICO_CFG_ORIGIN_REQUIREMENTS:
        return "requirements";
    case PICO_CFG_ORIGIN_DEFAULT:
    default:
        return "default";
    }
}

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

static ai_exec_rule_action_t
req_parse_rule_action(const char* s)
{
    if (!s || !s[0]) {
        return AI_EXEC_RULE_NONE;
    }
    if (strcasecmp(s, "allow") == 0) {
        return AI_EXEC_RULE_ALLOW;
    }
    if (strcasecmp(s, "prompt") == 0) {
        return AI_EXEC_RULE_PROMPT;
    }
    if (strcasecmp(s, "forbid") == 0 || strcasecmp(s, "deny") == 0) {
        return AI_EXEC_RULE_FORBID;
    }
    return AI_EXEC_RULE_NONE;
}

static void
req_add_or_replace_rule(ai_exec_policy_rule_t* rules,
                        size_t*                count,
                        const char*            prefix,
                        ai_exec_rule_action_t  action,
                        const char*            justification)
{
    if (!rules || !count || !prefix || !prefix[0] || action == AI_EXEC_RULE_NONE) {
        return;
    }
    for (size_t i = 0; i < *count; i++) {
        if (strcmp(rules[i].prefix, prefix) == 0) {
            rules[i].action = action;
            if (justification && justification[0]) {
                snprintf(rules[i].justification,
                         sizeof(rules[i].justification),
                         "%s",
                         justification);
            }
            return;
        }
    }
    if (*count < AI_MAX_EXEC_POLICY_RULES) {
        size_t idx = (*count)++;
        snprintf(rules[idx].prefix, sizeof(rules[idx].prefix), "%s", prefix);
        rules[idx].action = action;
        if (justification && justification[0]) {
            snprintf(rules[idx].justification,
                     sizeof(rules[idx].justification),
                     "%s",
                     justification);
        } else {
            rules[idx].justification[0] = '\0';
        }
    }
}

static bool
req_parse_approval_str(const char* s, ai_approval_policy_t* out)
{
    if (!s || !s[0] || !out) {
        return false;
    }
    if (strcasecmp(s, "untrusted") == 0) {
        *out = AI_APPROVAL_UNTRUSTED;
        return true;
    }
    if (strcasecmp(s, "on-request") == 0 || strcasecmp(s, "on_request") == 0) {
        *out = AI_APPROVAL_ON_REQUEST;
        return true;
    }
    if (strcasecmp(s, "on-failure") == 0 || strcasecmp(s, "on_failure") == 0) {
        *out = AI_APPROVAL_ON_FAILURE;
        return true;
    }
    if (strcasecmp(s, "never") == 0) {
        *out = AI_APPROVAL_NEVER;
        return true;
    }
    return false;
}

static bool
req_parse_sandbox_str(const char* s, ai_sandbox_mode_t* out)
{
    if (!s || !s[0] || !out) {
        return false;
    }
    if (strcasecmp(s, "read-only") == 0 || strcasecmp(s, "read_only") == 0) {
        *out = AI_SANDBOX_READ_ONLY;
        return true;
    }
    if (strcasecmp(s, "workspace-write") == 0 || strcasecmp(s, "workspace_write") == 0) {
        *out = AI_SANDBOX_WORKSPACE_WRITE;
        return true;
    }
    if (strcasecmp(s, "danger-full-access") == 0 || strcasecmp(s, "danger_full_access") == 0) {
        *out = AI_SANDBOX_DANGER_FULL_ACCESS;
        return true;
    }
    return false;
}

static void
req_merge_rule_array(pico_config_requirements_t* out, const csilk_json_t* arr)
{
    if (!out || !arr || !csilk_json_is_array(arr)) {
        return;
    }
    size_t n = csilk_json_array_size(arr);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* it = csilk_json_array_get(arr, i);
        if (!it || !csilk_json_is_object(it)) {
            continue;
        }
        const char* pfx = csilk_json_get_string(it, "prefix");
        const char* act_s = csilk_json_get_string(it, "action");
        if (!act_s || !act_s[0]) {
            act_s = csilk_json_get_string(it, "decision");
        }
        const char* just = csilk_json_get_string(it, "justification");
        ai_exec_rule_action_t act = req_parse_rule_action(act_s);
        if (pfx && pfx[0] && act != AI_EXEC_RULE_NONE) {
            req_add_or_replace_rule(out->rules, &out->rule_count, pfx, act, just);
        }
    }
}

static void
req_merge_rules_text(pico_config_requirements_t* out, const char* text)
{
    if (!out || !text || !text[0]) {
        return;
    }
    ai_exec_policy_rule_t* tmp = (ai_exec_policy_rule_t*)calloc(AI_MAX_EXEC_POLICY_RULES, sizeof(*tmp));
    if (!tmp) {
        return;
    }
    size_t n = coding_exec_policy_parse_rules_text(text, tmp, AI_MAX_EXEC_POLICY_RULES);
    for (size_t i = 0; i < n; i++) {
        req_add_or_replace_rule(out->rules, &out->rule_count, tmp[i].prefix, tmp[i].action, tmp[i].justification);
    }
    free(tmp);
}

static void
req_merge_rules_file(pico_config_requirements_t* out, const char* path)
{
    if (!out || !path || !path[0]) {
        return;
    }
    ai_exec_policy_rule_t* tmp = (ai_exec_policy_rule_t*)calloc(AI_MAX_EXEC_POLICY_RULES, sizeof(*tmp));
    if (!tmp) {
        return;
    }
    size_t n = coding_exec_policy_parse_rules_file(path, tmp, AI_MAX_EXEC_POLICY_RULES);
    for (size_t i = 0; i < n; i++) {
        req_add_or_replace_rule(out->rules, &out->rule_count, tmp[i].prefix, tmp[i].action, tmp[i].justification);
    }
    free(tmp);
}

int
pico_coding_requirements_load(pico_config_requirements_t* out,
                              bool                        strict,
                              char*                       err_buf,
                              size_t                      err_cap)
{
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));

    const char* req_path = NULL;
    bool        explicit_env = false;
    const char* env_pico = getenv("PICO_AGENT_REQUIREMENTS_FILE");
    const char* env_codex = getenv("CODEX_REQUIREMENTS_FILE");
    if (env_pico && env_pico[0]) {
        req_path = env_pico;
        explicit_env = true;
    } else if (env_codex && env_codex[0]) {
        req_path = env_codex;
        explicit_env = true;
    } else if (access("/etc/pico-agent/requirements.toml", R_OK) == 0) {
        req_path = "/etc/pico-agent/requirements.toml";
    } else if (access("/etc/codex/requirements.toml", R_OK) == 0) {
        req_path = "/etc/codex/requirements.toml";
    }

    if (!req_path) {
        return 0;
    }
    if (access(req_path, R_OK) != 0) {
        if (explicit_env && strict) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf,
                         err_cap,
                         "requirements file not readable: %s (%s)",
                         req_path,
                         strerror(errno));
            }
            return -1;
        }
        return 0;
    }

    bool          found = false;
    csilk_json_t* doc = pico_coding_toml_parse_file_ex(req_path, strict, &found, err_buf, err_cap);
    if (!doc) {
        if (strict || explicit_env) {
            if (err_buf && err_cap > 0 && !err_buf[0]) {
                snprintf(err_buf, err_cap, "failed to parse requirements file: %s", req_path);
            }
            return strict ? -1 : 0;
        }
        return 0;
    }

    int rc = 0;
    out->loaded = true;
    snprintf(out->source_path, sizeof(out->source_path), "%s", req_path);

    const csilk_json_t* aap = csilk_json_get_array(doc, "allowed_approval_policies");
    if (aap && csilk_json_is_array(aap)) {
        out->has_allowed_approval_policies = true;
        size_t n = csilk_json_array_size(aap);
        for (size_t i = 0; i < n; i++) {
            const char*          vs = csilk_json_string_value(csilk_json_array_get(aap, i));
            ai_approval_policy_t pol = AI_APPROVAL_UNTRUSTED;
            if (req_parse_approval_str(vs, &pol)) {
                out->allowed_approval[(int)pol] = true;
            } else if (strict) {
                if (err_buf && err_cap > 0) {
                    snprintf(err_buf,
                             err_cap,
                             "invalid approval policy '%s' in %s",
                             vs ? vs : "",
                             req_path);
                }
                rc = -1;
                goto done;
            }
        }
    }

    const csilk_json_t* asm_arr = csilk_json_get_array(doc, "allowed_sandbox_modes");
    if (asm_arr && csilk_json_is_array(asm_arr)) {
        out->has_allowed_sandbox_modes = true;
        size_t n = csilk_json_array_size(asm_arr);
        for (size_t i = 0; i < n; i++) {
            const char*       vs = csilk_json_string_value(csilk_json_array_get(asm_arr, i));
            ai_sandbox_mode_t sb = AI_SANDBOX_READ_ONLY;
            if (req_parse_sandbox_str(vs, &sb)) {
                out->allowed_sandbox[(int)sb] = true;
            } else if (strict) {
                if (err_buf && err_cap > 0) {
                    snprintf(err_buf,
                             err_cap,
                             "invalid sandbox mode '%s' in %s",
                             vs ? vs : "",
                             req_path);
                }
                rc = -1;
                goto done;
            }
        }
    }

    const csilk_json_t* awsm = csilk_json_get_array(doc, "allowed_web_search_modes");
    if (awsm && csilk_json_is_array(awsm)) {
        out->has_allowed_web_search_modes = true;
        size_t n = csilk_json_array_size(awsm);
        for (size_t i = 0; i < n; i++) {
            const char* vs = csilk_json_string_value(csilk_json_array_get(awsm, i));
            if (vs && strcasecmp(vs, "disabled") == 0) {
                out->allow_web_disabled = true;
            } else if (vs && strcasecmp(vs, "cached") == 0) {
                out->allow_web_cached = true;
            } else if (vs && strcasecmp(vs, "live") == 0) {
                out->allow_web_live = true;
            } else if (strict) {
                if (err_buf && err_cap > 0) {
                    snprintf(err_buf,
                             err_cap,
                             "invalid web_search mode '%s' in %s",
                             vs ? vs : "",
                             req_path);
                }
                rc = -1;
                goto done;
            }
        }
    }

    const csilk_json_t* net_n = csilk_json_get(doc, "allow_sandbox_network");
    if (!net_n) {
        net_n = csilk_json_get(doc, "sandbox_network_access");
    }
    if (net_n && csilk_json_is_bool(net_n)) {
        out->has_allow_sandbox_network = true;
        out->allow_sandbox_network = csilk_json_bool_value(net_n);
    }

    const char* er = csilk_json_get_string(doc, "enforce_residency");
    if (er && er[0]) {
        snprintf(out->enforce_residency, sizeof(out->enforce_residency), "%s", er);
    }

    const csilk_json_t* rules_obj = csilk_json_get_object(doc, "rules");
    if (rules_obj && csilk_json_is_object(rules_obj)) {
        const char* pfx_rules = csilk_json_get_string(rules_obj, "prefix_rules");
        if (pfx_rules && pfx_rules[0]) {
            req_merge_rules_text(out, pfx_rules);
        }
        const char* rules_file = csilk_json_get_string(rules_obj, "rules_file");
        if (rules_file && rules_file[0]) {
            req_merge_rules_file(out, rules_file);
        }
        const csilk_json_t* sub_arr = csilk_json_get_array(rules_obj, "rules");
        if (sub_arr) {
            req_merge_rule_array(out, sub_arr);
        }
    }
    const csilk_json_t* top_rules = csilk_json_get_array(doc, "rules");
    if (top_rules) {
        req_merge_rule_array(out, top_rules);
    }

done:
    csilk_json_free(doc);
    if (rc != 0) {
        memset(out, 0, sizeof(*out));
    }
    return rc;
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
        req_add_or_replace_rule(cfg->exec_rules,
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

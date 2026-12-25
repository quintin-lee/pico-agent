#include "cli/config/coding_config_requirements_priv.h"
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

void
coding_config_requirements_priv_add_or_replace_rule(ai_exec_policy_rule_t* rules,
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
            coding_config_requirements_priv_add_or_replace_rule(
                out->rules, &out->rule_count, pfx, act, just);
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
        coding_config_requirements_priv_add_or_replace_rule(
            out->rules, &out->rule_count, tmp[i].prefix, tmp[i].action, tmp[i].justification);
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
        coding_config_requirements_priv_add_or_replace_rule(
            out->rules, &out->rule_count, tmp[i].prefix, tmp[i].action, tmp[i].justification);
    }
    free(tmp);
}

static int
req_load_one_file(const char*                 req_path,
                  bool                        must_fail_closed,
                  bool                        strict,
                  pico_config_requirements_t* out,
                  char*                       err_buf,
                  size_t                      err_cap)
{
    if (access(req_path, R_OK) != 0) {
        if (must_fail_closed || strict) {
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
        if (err_buf && err_cap > 0 && !err_buf[0]) {
            snprintf(err_buf, err_cap, "failed to parse requirements file: %s", req_path);
        }
        return (strict || must_fail_closed) ? -1 : 0;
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
                    snprintf(err_buf, err_cap, "invalid approval policy '%s' in %s", vs ? vs : "", req_path);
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
                    snprintf(err_buf, err_cap, "invalid sandbox mode '%s' in %s", vs ? vs : "", req_path);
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
                    snprintf(err_buf, err_cap, "invalid web_search mode '%s' in %s", vs ? vs : "", req_path);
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
        if (pfx_rules && pfx_rules[0]) req_merge_rules_text(out, pfx_rules);
        const char* rules_file = csilk_json_get_string(rules_obj, "rules_file");
        if (rules_file && rules_file[0]) req_merge_rules_file(out, rules_file);
        const csilk_json_t* sub_arr = csilk_json_get_array(rules_obj, "rules");
        if (sub_arr) req_merge_rule_array(out, sub_arr);
    }
    const csilk_json_t* top_rules = csilk_json_get_array(doc, "rules");
    if (top_rules) req_merge_rule_array(out, top_rules);

done:
    csilk_json_free(doc);
    if (rc != 0) memset(out, 0, sizeof(*out));
    return rc;
}

static void
req_intersect_tighter(pico_config_requirements_t* dst, const pico_config_requirements_t* extra)
{
    if (!extra->loaded) return;
    if (!dst->loaded) { *dst = *extra; return; }
    if (extra->has_allowed_approval_policies) {
        if (!dst->has_allowed_approval_policies) {
            dst->has_allowed_approval_policies = true;
            memcpy(dst->allowed_approval, extra->allowed_approval, sizeof(dst->allowed_approval));
        } else {
            for (int i = 0; i < 4; i++) dst->allowed_approval[i] = dst->allowed_approval[i] && extra->allowed_approval[i];
        }
    }
    if (extra->has_allowed_sandbox_modes) {
        if (!dst->has_allowed_sandbox_modes) {
            dst->has_allowed_sandbox_modes = true;
            memcpy(dst->allowed_sandbox, extra->allowed_sandbox, sizeof(dst->allowed_sandbox));
        } else {
            for (int i = 0; i < 3; i++) dst->allowed_sandbox[i] = dst->allowed_sandbox[i] && extra->allowed_sandbox[i];
        }
    }
    if (extra->has_allowed_web_search_modes) {
        if (!dst->has_allowed_web_search_modes) {
            dst->has_allowed_web_search_modes = true;
            dst->allow_web_disabled = extra->allow_web_disabled;
            dst->allow_web_cached = extra->allow_web_cached;
            dst->allow_web_live = extra->allow_web_live;
        } else {
            dst->allow_web_disabled = dst->allow_web_disabled && extra->allow_web_disabled;
            dst->allow_web_cached = dst->allow_web_cached && extra->allow_web_cached;
            dst->allow_web_live = dst->allow_web_live && extra->allow_web_live;
        }
    }
    if (extra->has_allow_sandbox_network && !extra->allow_sandbox_network) {
        dst->has_allow_sandbox_network = true;
        dst->allow_sandbox_network = false;
    }
    if (!dst->enforce_residency[0] && extra->enforce_residency[0]) {
        snprintf(dst->enforce_residency, sizeof(dst->enforce_residency), "%s", extra->enforce_residency);
    }
    for (size_t i = 0; i < extra->rule_count; i++) {
        bool merged = false;
        for (size_t j = 0; j < dst->rule_count; j++) {
            if (strcmp(dst->rules[j].prefix, extra->rules[i].prefix) == 0) {
                if (extra->rules[i].action > dst->rules[j].action) {
                    dst->rules[j].action = extra->rules[i].action;
                    if (extra->rules[i].justification[0]) {
                        snprintf(dst->rules[j].justification, sizeof(dst->rules[j].justification),
                                 "%s", extra->rules[i].justification);
                    }
                }
                merged = true;
                break;
            }
        }
        if (!merged && dst->rule_count < AI_MAX_EXEC_POLICY_RULES) {
            dst->rules[dst->rule_count++] = extra->rules[i];
        }
    }
}

int
pico_coding_requirements_load(pico_config_requirements_t* out,
                              bool                        strict,
                              char*                       err_buf,
                              size_t                      err_cap)
{
    if (err_buf && err_cap > 0) err_buf[0] = '\0';
    if (!out) return -1;
    memset(out, 0, sizeof(*out));

    const char* sys_path = NULL;
    if (access("/etc/pico-agent/requirements.toml", F_OK) == 0) {
        sys_path = "/etc/pico-agent/requirements.toml";
    } else if (access("/etc/codex/requirements.toml", F_OK) == 0) {
        sys_path = "/etc/codex/requirements.toml";
    }
    if (sys_path && req_load_one_file(sys_path, true, strict, out, err_buf, err_cap) != 0) {
        return -1;
    }

    const char* env_path = getenv("PICO_AGENT_REQUIREMENTS_FILE");
    if (!env_path || !env_path[0]) env_path = getenv("CODEX_REQUIREMENTS_FILE");
    if (env_path && env_path[0]) {
        pico_config_requirements_t* env_req =
            (pico_config_requirements_t*)calloc(1, sizeof(*env_req));
        if (!env_req) return -1;
        int rc = req_load_one_file(env_path, false, strict, env_req, err_buf, err_cap);
        if (rc != 0) {
            free(env_req);
            if (!out->loaded) memset(out, 0, sizeof(*out));
            return -1;
        }
        req_intersect_tighter(out, env_req);
        free(env_req);
    }
    return 0;
}

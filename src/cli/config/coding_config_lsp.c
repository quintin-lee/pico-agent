#include "cli/config/coding_config_priv.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

static void
apply_one_lsp_server(pico_coding_config_t* cfg,
                     const char*           lang,
                     const csilk_json_t*   srv_obj,
                     bool                  restricted)
{
    if (!lang || !lang[0] || !srv_obj || !csilk_json_is_object(srv_obj)) {
        return;
    }
    size_t slot = cfg->lsp_server_count;
    for (size_t i = 0; i < cfg->lsp_server_count; i++) {
        if (strcasecmp(cfg->lsp_servers[i].language, lang) == 0) {
            slot = i;
            break;
        }
    }
    if (slot >= CODING_LSP_MAX_CUSTOM_SERVERS) {
        return;
    }
    coding_lsp_server_override_t* ov = &cfg->lsp_servers[slot];
    if (slot == cfg->lsp_server_count) {
        memset(ov, 0, sizeof(*ov));
        snprintf(ov->language, sizeof(ov->language), "%s", lang);
        cfg->lsp_server_count++;
    }
    const csilk_json_t* en = csilk_json_get(srv_obj, "enabled");
    if (en && csilk_json_is_bool(en)) {
        ov->has_enabled = true;
        ov->enabled = csilk_json_bool_value(en);
    }
    const char* cmd = csilk_json_get_string(srv_obj, "command");
    const csilk_json_t* args = csilk_json_get_array(srv_obj, "args");
    if ((cmd && cmd[0]) || (args && csilk_json_is_array(args))) {
        if (restricted) {
            /* Untrusted workspace must NEVER override executable commands/args (prevents RCE). */
            cfg->workspace_trust_restricted = true;
            cfg->lsp_custom_commands_restricted = true;
            return;
        }
        if (cmd && cmd[0]) {
            snprintf(ov->command, sizeof(ov->command), "%s", cmd);
        }
        if (args && csilk_json_is_array(args)) {
            ov->arg_count = 0;
            size_t n = csilk_json_array_size(args);
            for (size_t i = 0; i < n && ov->arg_count < CODING_LSP_MAX_ARGS; i++) {
                const char* a = csilk_json_string_value(csilk_json_array_get(args, i));
                if (a && a[0]) {
                    snprintf(ov->args[ov->arg_count++], sizeof(ov->args[0]), "%s", a);
                }
            }
        }
    }
}

void
pico_cfg_apply_lsp_json(pico_coding_config_t* cfg, const csilk_json_t* lsp_obj, bool restricted)
{
    if (!cfg || !lsp_obj || !csilk_json_is_object(lsp_obj)) {
        return;
    }
    const csilk_json_t* v = csilk_json_get(lsp_obj, "enabled");
    if (v && csilk_json_is_bool(v)) {
        cfg->has_lsp_enabled = true;
        cfg->lsp_enabled = csilk_json_bool_value(v);
    }
    v = csilk_json_get(lsp_obj, "auto_diagnostics");
    if (v && csilk_json_is_bool(v)) {
        cfg->has_lsp_auto_diagnostics = true;
        cfg->lsp_auto_diagnostics = csilk_json_bool_value(v);
    }
    v = csilk_json_get(lsp_obj, "sandbox");
    if (v && csilk_json_is_bool(v)) {
        if (restricted && !csilk_json_bool_value(v)) {
            cfg->workspace_trust_restricted = true;
        } else {
            cfg->has_lsp_sandbox = true;
            cfg->lsp_sandbox = csilk_json_bool_value(v);
        }
    }
    v = csilk_json_get(lsp_obj, "timeout_ms");
    if (v && csilk_json_is_number(v)) {
        int t = (int)csilk_json_as_int64(v, 0);
        if (t >= 500 && t <= 60000) cfg->lsp_timeout_ms = t;
    }
    v = csilk_json_get(lsp_obj, "idle_ttl_sec");
    if (v && csilk_json_is_number(v)) {
        int ttl = (int)csilk_json_as_int64(v, 0);
        if (ttl >= 30 && ttl <= 3600) cfg->lsp_idle_ttl_sec = ttl;
    }
    v = csilk_json_get(lsp_obj, "max_servers");
    if (v && csilk_json_is_number(v)) {
        int ms = (int)csilk_json_as_int64(v, 0);
        if (ms >= 1 && ms <= 8) cfg->lsp_max_servers = ms;
    }
    const csilk_json_t* srvs = csilk_json_get_object(lsp_obj, "servers");
    if (srvs && csilk_json_is_object(srvs)) {
        size_t n = csilk_json_object_size(srvs);
        for (size_t i = 0; i < n; i++) {
            const char* k = csilk_json_object_key(srvs, i);
            const csilk_json_t* val = csilk_json_object_val(srvs, i);
            apply_one_lsp_server(cfg, k, val, restricted);
        }
    }
}

void
pico_coding_config_apply_lsp_runtime(const pico_coding_config_t* cfg)
{
    if (!cfg) return;
    coding_lsp_runtime_cfg_t rt;
    coding_lsp_runtime_cfg_default(&rt);
    if (cfg->has_lsp_enabled) rt.enabled = cfg->lsp_enabled;
    if (cfg->lsp_timeout_ms > 0) rt.timeout_ms = cfg->lsp_timeout_ms;
    if (cfg->lsp_idle_ttl_sec > 0) rt.idle_ttl_sec = cfg->lsp_idle_ttl_sec;
    if (cfg->lsp_max_servers > 0) rt.max_servers = cfg->lsp_max_servers;
    if (cfg->has_lsp_auto_diagnostics) rt.auto_diagnostics_on_patch = cfg->lsp_auto_diagnostics;
    if (cfg->has_lsp_sandbox) rt.sandbox_enabled = cfg->lsp_sandbox;
    rt.allow_custom_commands = !cfg->lsp_custom_commands_restricted && !cfg->workspace_trust_restricted;
    rt.server_count = cfg->lsp_server_count <= CODING_LSP_MAX_CUSTOM_SERVERS
        ? cfg->lsp_server_count : CODING_LSP_MAX_CUSTOM_SERVERS;
    for (size_t i = 0; i < rt.server_count; i++) {
        rt.servers[i] = cfg->lsp_servers[i];
    }
    coding_lsp_set_runtime_config(&rt);
}

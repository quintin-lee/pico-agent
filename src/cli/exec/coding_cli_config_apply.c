#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config_priv.h"

#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/tools/web_search_tool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int
coding_cli_apply_layered_config(const char* ws_real, cli_opts_t* opts, pico_coding_config_t* out_cfg)
{
    pico_coding_config_load_opts_t load_opts = {
        .strict = opts->strict_config,
        .ignore_user_config = opts->ignore_user_config,
        .ignore_rules = opts->ignore_rules,
    };
    pico_coding_config_set_default_load_opts(&load_opts);
    char cfg_err[256] = {0};
    if (pico_coding_config_load_ex(ws_real, opts->profile, &load_opts, out_cfg, cfg_err, sizeof(cfg_err)) != 0) {
        fprintf(stderr, "Config error: %s\n", cfg_err[0] ? cfg_err : "invalid configuration");
        return -1;
    }
    for (size_t i = 0; i < opts->config_override_count; i++) {
        if (pico_coding_config_apply_override(out_cfg, opts->config_overrides[i]) != 0) {
            if (opts->strict_config) {
                fprintf(stderr, "Config error: invalid -c override: %s\n", opts->config_overrides[i]);
                return -1;
            }
            fprintf(stderr, "WARN: ignored invalid -c override: %s\n", opts->config_overrides[i]);
        }
    }
    coding_exec_policy_set_rules(out_cfg->exec_rules, out_cfg->exec_rule_count);
    coding_shell_env_policy_set(&out_cfg->env_policy);
    coding_hooks_set_with_plugins(&out_cfg->hooks);
    if (out_cfg->has_hooks_enabled) {
        coding_hooks_set_enabled(out_cfg->hooks_enabled);
    }
    if (out_cfg->has_mcp_pool) {
        coding_local_mcp_set_pool_enabled(out_cfg->mcp_pool);
    }
    if (out_cfg->has_mcp_lazy_startup) {
        coding_local_mcp_set_lazy_startup(out_cfg->mcp_lazy_startup);
    }
    pico_coding_config_apply_lsp_runtime(out_cfg);
    coding_subagent_set_limits(out_cfg->subagent_max_concurrent,
                               out_cfg->subagent_max_depth,
                               out_cfg->subagent_default_max_turns);
    coding_subagent_set_job_max_runtime(out_cfg->subagent_job_max_runtime_sec);
    coding_subagent_set_auto_mode(out_cfg->has_subagent_auto_mode
                                      ? coding_subagent_auto_mode_from_string(out_cfg->subagent_auto_mode)
                                      : CODING_SUBAGENT_AUTO_BALANCED);
    coding_context_set_overrides(out_cfg->personality,
                                 out_cfg->developer_instructions,
                                 out_cfg->model_instructions_file);
    coding_sandbox_set_default_network_access(out_cfg->has_sandbox_network
                                                  ? out_cfg->sandbox_network_access
                                                  : false);
    coding_context_set_doc_config((size_t)(out_cfg->project_doc_max_bytes > 0
                                               ? out_cfg->project_doc_max_bytes
                                               : 0),
                                  out_cfg->project_doc_fallback_filenames,
                                  out_cfg->project_doc_fallback_count);
    coding_context_set_verbosity(out_cfg->model_verbosity);
    if (opts->fast_mode) {
        snprintf(out_cfg->service_tier, sizeof(out_cfg->service_tier), "fast");
        out_cfg->origin_service_tier = PICO_CFG_ORIGIN_CLI;
    }
    coding_context_set_model_wire_opts(out_cfg->service_tier, out_cfg->model_reasoning_summary);
    coding_context_set_memories_config(out_cfg->has_memories_enabled ? out_cfg->memories_enabled : true,
                                       out_cfg->memories_max_bytes);
    pico_coding_config_apply_otel(out_cfg);
    if (out_cfg->web_search_mode[0]) {
        ai_web_search_set_mode(out_cfg->web_search_mode);
    }

    if (!opts->provider && out_cfg->provider[0]) {
        opts->provider = out_cfg->provider;
    }
    if (!opts->model && out_cfg->model[0]) {
        opts->model = out_cfg->model;
    }
    if (!opts->reasoning_effort && out_cfg->reasoning_effort[0]) {
        opts->reasoning_effort = out_cfg->reasoning_effort;
    }
    if (!opts->has_sandbox && out_cfg->has_sandbox) {
        opts->sandbox = out_cfg->sandbox;
    }
    if (!opts->has_approval && out_cfg->has_approval) {
        opts->approval = out_cfg->approval;
    }
    if (!opts->has_max_turns && out_cfg->max_turns > 0) {
        opts->max_turns = out_cfg->max_turns;
    }
    if (!opts->has_thinking && out_cfg->has_thinking) {
        opts->enable_thinking = out_cfg->enable_thinking;
    }
    if (!opts->has_web_search && out_cfg->has_web_search) {
        opts->enable_web_search = out_cfg->web_search;
    }
    if (opts->has_web_search) {
        if (opts->enable_web_search) {
            if (strcmp(out_cfg->web_search_mode, "cached") == 0) {
                ai_web_search_set_mode("cached");
            } else {
                ai_web_search_set_mode("live");
            }
        } else {
            ai_web_search_set_mode("disabled");
        }
    }
    /* Re-enforce administrator requirements after CLI flags and -c overrides */
    {
        pico_config_requirements_t* reqs =
            (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
        if (reqs) {
            if (pico_coding_requirements_load(reqs, opts->strict_config, cfg_err, sizeof(cfg_err)) != 0) {
                fprintf(stderr, "Config error: %s\n", cfg_err[0] ? cfg_err : "invalid requirements");
                free(reqs);
                return -1;
            }
            if (reqs->loaded) {
                if (!pico_coding_requirements_allows_sandbox(reqs, opts->sandbox)) {
                    if (opts->has_sandbox) {
                        fprintf(stderr,
                                "Config error: sandbox mode '%s' is disallowed by requirements (%s)\n",
                                ai_sandbox_mode_to_string(opts->sandbox),
                                reqs->source_path);
                        free(reqs);
                        return -1;
                    }
                    opts->sandbox = pico_coding_requirements_clamp_sandbox(reqs, opts->sandbox, NULL);
                }
                if (!pico_coding_requirements_allows_approval(reqs, opts->approval)) {
                    if (opts->has_approval) {
                        fprintf(stderr,
                                "Config error: approval policy '%s' is disallowed by requirements (%s)\n",
                                ai_approval_policy_to_string(opts->approval),
                                reqs->source_path);
                        free(reqs);
                        return -1;
                    }
                    opts->approval = pico_coding_requirements_clamp_approval(reqs, opts->approval, NULL);
                }
                const char* cur_ws_mode = opts->enable_web_search
                                              ? (strcmp(out_cfg->web_search_mode, "cached") == 0
                                                     ? "cached"
                                                     : "live")
                                              : "disabled";
                if (!pico_coding_requirements_allows_web_search(reqs, cur_ws_mode)) {
                    if (opts->has_web_search) {
                        fprintf(stderr,
                                "Config error: web_search mode '%s' is disallowed by requirements (%s)\n",
                                cur_ws_mode,
                                reqs->source_path);
                        free(reqs);
                        return -1;
                    }
                    char clamped_ws[16] = {0};
                    pico_coding_requirements_clamp_web_search(
                        reqs, cur_ws_mode, clamped_ws, sizeof(clamped_ws), NULL);
                    snprintf(out_cfg->web_search_mode, sizeof(out_cfg->web_search_mode), "%s", clamped_ws);
                    out_cfg->has_web_search = true;
                    out_cfg->web_search = (strcmp(clamped_ws, "disabled") != 0);
                    opts->enable_web_search = out_cfg->web_search;
                    ai_web_search_set_mode(clamped_ws);
                }
                if (out_cfg->has_sandbox_network &&
                    !pico_coding_requirements_allows_sandbox_network(
                        reqs, out_cfg->sandbox_network_access)) {
                    if (out_cfg->origin_sandbox_network == PICO_CFG_ORIGIN_CLI) {
                        fprintf(stderr,
                                "Config error: sandbox_network_access=true is disallowed by requirements (%s)\n",
                                reqs->source_path);
                        free(reqs);
                        return -1;
                    }
                    out_cfg->sandbox_network_access = false;
                    coding_sandbox_set_default_network_access(false);
                }
                (void)pico_coding_requirements_enforce_config(reqs, out_cfg, false, NULL, 0);
                coding_exec_policy_set_rules(out_cfg->exec_rules, out_cfg->exec_rule_count);
            }
            free(reqs);
        }
    }
    for (size_t i = 0;
         i < out_cfg->extra_writable_dir_count &&
         opts->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS;
         i++) {
        opts->extra_writable_dirs[opts->extra_writable_dir_count++] = out_cfg->extra_writable_dirs[i];
    }
    return 0;
}

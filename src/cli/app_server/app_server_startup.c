/**
 * @file app_server_startup.c
 * @brief CLI parsing, config application and requirements enforcement for the
 *        app-server startup path. Split out of app_server.c to keep the
 *        main entry point under the file-size threshold.
 */
#include "cli/app_server/app_server_startup_priv.h"

#include "cli/config/coding_config.h"
#include "cli/config/coding_config_priv.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/tools/web_search_tool.h"

#include <stdio.h>
#include <string.h>

int
app_srv_parse_args(int argc, char** argv, app_srv_opts_t* out)
{
    if (!out) {
        return -1;
    }
    out->cwd = ".";
    out->profile = NULL;
    out->extra_cnt = 0;
    out->has_sb = false;
    out->has_ap = false;
    out->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    out->approval = AI_APPROVAL_ON_REQUEST;
    out->config_path = NULL;
    out->listen_url = NULL;
    out->strict_config = false;
    out->ignore_user_config = false;
    out->ignore_rules = false;
    out->thread_host = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: pico-agent app-server [OPTIONS] [COMMAND]\n"
                   "Commands:\n"
                   "  generate-json-schema --out <DIR>   Export JSON Schema v2 bundle\n"
                   "  generate-ts --out <DIR>            Export TypeScript v2 bindings\n"
                   "Options:\n"
                   "  --thread-host                      Run unified multi-project/thread host mode\n"
                   "  --cwd, -C <dir>                    Workspace directory\n"
                   "  --add-dir <dir>                    Extra writable directory\n"
                   "  --profile, -p <name>               Config profile\n"
                   "  --sandbox <mode>                   read-only|workspace-write|danger-full-access\n"
                   "  --approval <policy>                on-request|on-failure|never\n"
                   "  --approve-for-me                   Auto-approve inside workspace-write sandbox\n"
                   "  --strict-config                    Fail on invalid or unknown config fields\n"
                   "  --ignore-user-config               Do not load user config files\n"
                   "  --ignore-rules                     Do not load execpolicy .rules files\n"
                   "  --listen <url>                     stdio:// (default), unix://PATH, or ws://127.0.0.1:PORT\n"
                   "  --stdio                            Use stdio transport\n"
                   "  --config <path>                    Explicit ai.json path\n");
            return 1;
        } else if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
            out->cwd = argv[++i];
        } else if (strcmp(argv[i], "--add-dir") == 0 && i + 1 < argc) {
            if (out->extra_cnt < AI_MAX_EXTRA_WRITABLE_DIRS) {
                out->extra_dirs[out->extra_cnt++] = argv[++i];
            } else {
                i++;
            }
        } else if ((strcmp(argv[i], "--profile") == 0 || strcmp(argv[i], "-p") == 0) && i + 1 < argc) {
            out->profile = argv[++i];
        } else if (strcmp(argv[i], "--sandbox") == 0 && i + 1 < argc) {
            out->sandbox = ai_sandbox_mode_from_string(argv[++i]);
            out->has_sb = true;
        } else if (strcmp(argv[i], "--approval") == 0 && i + 1 < argc) {
            out->approval = ai_approval_policy_from_string(argv[++i]);
            out->has_ap = true;
        } else if (strcmp(argv[i], "--approve-for-me") == 0) {
            out->approval = AI_APPROVAL_NEVER;
            out->has_ap = true;
            if (!out->has_sb) {
                out->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
                out->has_sb = true;
            }
        } else if (strcmp(argv[i], "--strict-config") == 0) {
            out->strict_config = true;
        } else if (strcmp(argv[i], "--ignore-user-config") == 0) {
            out->ignore_user_config = true;
        } else if (strcmp(argv[i], "--ignore-rules") == 0) {
            out->ignore_rules = true;
        } else if (strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
            out->listen_url = argv[++i];
        } else if (strcmp(argv[i], "--stdio") == 0) {
            out->listen_url = "stdio://";
        } else if (strcmp(argv[i], "--thread-host") == 0) {
            out->thread_host = true;
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            out->config_path = argv[++i];
        }
    }
    return 0;
}

void
app_srv_startup_apply_coding_config(app_server_t* srv, const char* profile)
{
    coding_exec_policy_set_rules(srv->coding_cfg.exec_rules, srv->coding_cfg.exec_rule_count);
    coding_shell_env_policy_set(&srv->coding_cfg.env_policy);
    coding_hooks_set_with_plugins(&srv->coding_cfg.hooks);
    /* Thinking is ON by default; config (thinking=false) still overrides. */
    if (!srv->coding_cfg.has_thinking) {
        srv->coding_cfg.has_thinking = true;
        srv->coding_cfg.enable_thinking = true;
    }
    if (srv->coding_cfg.has_hooks_enabled) {
        coding_hooks_set_enabled(srv->coding_cfg.hooks_enabled);
    }
    if (srv->coding_cfg.has_mcp_pool) {
        coding_local_mcp_set_pool_enabled(srv->coding_cfg.mcp_pool);
    }
    if (srv->coding_cfg.has_mcp_lazy_startup) {
        coding_local_mcp_set_lazy_startup(srv->coding_cfg.mcp_lazy_startup);
    }
    pico_coding_config_apply_lsp_runtime(&srv->coding_cfg);
    coding_local_mcp_set_elicitation_handler(app_srv_mcp_elicitation_cb, srv);
    coding_subagent_set_limits(srv->coding_cfg.subagent_max_concurrent,
                               srv->coding_cfg.subagent_max_depth,
                               srv->coding_cfg.subagent_default_max_turns);
    coding_subagent_set_job_max_runtime(srv->coding_cfg.subagent_job_max_runtime_sec);
    coding_subagent_set_auto_mode(srv->coding_cfg.has_subagent_auto_mode
                                      ? coding_subagent_auto_mode_from_string(srv->coding_cfg.subagent_auto_mode)
                                      : CODING_SUBAGENT_AUTO_BALANCED);
    coding_subagent_set_event_callback(app_srv_on_subagent_event, srv);
    coding_context_set_overrides(srv->coding_cfg.personality,
                                 srv->coding_cfg.developer_instructions,
                                 srv->coding_cfg.model_instructions_file);
    coding_sandbox_set_default_network_access(srv->coding_cfg.has_sandbox_network
                                                  ? srv->coding_cfg.sandbox_network_access
                                                  : false);
    coding_context_set_doc_config((size_t)(srv->coding_cfg.project_doc_max_bytes > 0
                                               ? srv->coding_cfg.project_doc_max_bytes
                                               : 0),
                                  srv->coding_cfg.project_doc_fallback_filenames,
                                  srv->coding_cfg.project_doc_fallback_count);
    coding_context_set_verbosity(srv->coding_cfg.model_verbosity);
    coding_context_set_model_wire_opts(srv->coding_cfg.service_tier,
                                       srv->coding_cfg.model_reasoning_summary);
    coding_context_set_memories_config(
        srv->coding_cfg.has_memories_enabled ? srv->coding_cfg.memories_enabled : true,
        srv->coding_cfg.memories_max_bytes);
    pico_coding_config_apply_otel(&srv->coding_cfg);
    if (srv->coding_cfg.web_search_mode[0]) {
        ai_web_search_set_mode(srv->coding_cfg.web_search_mode);
    }
    if (profile && profile[0]) {
        snprintf(srv->profile, sizeof(srv->profile), "%s", profile);
    }
}

bool
app_srv_startup_enforce_requirements(app_server_t* srv,
                                     bool has_sb,
                                     bool has_ap,
                                     char* err_buf,
                                     size_t err_cap)
{
    pico_config_requirements_t* reqs =
        (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
    if (!reqs) {
        return true; /* out of memory: skip enforcement, startup continues */
    }
    if (pico_coding_requirements_load(reqs, srv->strict_config, err_buf, err_cap) != 0) {
        fprintf(stderr, "app-server: requirements error: %s\n",
                (err_buf && err_buf[0]) ? err_buf : "invalid requirements");
        free(reqs);
        return false;
    }
    if (reqs->loaded) {
        if (!pico_coding_requirements_allows_sandbox(reqs, srv->sandbox)) {
            if (has_sb) {
                fprintf(stderr,
                        "app-server: sandbox mode '%s' is disallowed by requirements (%s)\n",
                        ai_sandbox_mode_to_string(srv->sandbox),
                        reqs->source_path);
                free(reqs);
                return false;
            }
            srv->sandbox = pico_coding_requirements_clamp_sandbox(reqs, srv->sandbox, NULL);
        }
        if (!pico_coding_requirements_allows_approval(reqs, srv->approval)) {
            if (has_ap) {
                fprintf(stderr,
                        "app-server: approval policy '%s' is disallowed by requirements (%s)\n",
                        ai_approval_policy_to_string(srv->approval),
                        reqs->source_path);
                free(reqs);
                return false;
            }
            srv->approval = pico_coding_requirements_clamp_approval(reqs, srv->approval, NULL);
        }
        const char* ws_m = srv->enable_web_search
                               ? (strcmp(srv->coding_cfg.web_search_mode, "cached") == 0
                                      ? "cached"
                                      : "live")
                               : "disabled";
        if (!pico_coding_requirements_allows_web_search(reqs, ws_m)) {
            char next_wm[16] = {0};
            pico_coding_requirements_clamp_web_search(reqs, ws_m, next_wm, sizeof(next_wm), NULL);
            snprintf(srv->coding_cfg.web_search_mode,
                     sizeof(srv->coding_cfg.web_search_mode),
                     "%s",
                     next_wm);
            srv->enable_web_search = (strcmp(next_wm, "disabled") != 0);
            ai_web_search_set_mode(next_wm);
        }
    }
    free(reqs);
    return true;
}
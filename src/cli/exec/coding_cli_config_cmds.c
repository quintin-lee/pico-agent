#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"
#include "cli/tui/coding_tui.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/model/vision.h"
#include "services/ai/policy/permission.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/web_search_tool.h"
#include "services/ai/ai_tools.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int
pico_cli_run_config(int argc, char** argv)
{
    if (argc > 0 && (strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0)) {
        printf("Usage:\n"
               "  pico-agent config [show] [-C <dir>] [-p <profile>] [--json]\n"
               "  pico-agent config get <key> [-C <dir>] [-p <profile>]\n"
               "  pico-agent config set <key> <value> [--workspace] [-C <dir>]\n"
               "  pico-agent config unset <key> [--workspace] [-C <dir>]\n"
               "  pico-agent config trust|untrust [-C <dir>]\n"
               "  pico-agent config rules [list | add <allow|prompt|forbid> <prefix> [--workspace] | remove <prefix> [--workspace]] [-C <dir>]\n"
               "  pico-agent config profiles [-C <dir>]\n");
        return 0;
    }

    const char* sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "show";
    int         arg_i = (argc > 0 && argv[0][0] != '-') ? 1 : 0;

    if (strcmp(sub, "trust") == 0 || strcmp(sub, "untrust") == 0) {
        const char* cwd = ".";
        for (int i = arg_i; i < argc; i++) {
            if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            fprintf(stderr, "Error: workspace directory does not exist: %s\n", cwd);
            return 1;
        }
        bool trusted = (strcmp(sub, "trust") == 0);
        char err_buf[256] = {0};
        if (pico_coding_config_set_trust(ws_real, trusted, err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to update trust");
            return 1;
        }
        printf("Workspace %s marked as %s\n", ws_real, trusted ? "trusted" : "untrusted");
        return 0;
    }

    if (strcmp(sub, "get") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent config get <key> [-C <dir>] [-p <profile>]\n");
            return 1;
        }
        const char* key = argv[1];
        const char* cwd = ".";
        const char* profile = NULL;
        for (int i = 2; i < argc; i++) {
            if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--profile") == 0) && i + 1 < argc) {
                profile = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        pico_coding_config_t cfg;
        pico_coding_config_load(ws_real, profile, &cfg);
        if (strcmp(key, "model") == 0) printf("%s\n", cfg.model);
        else if (strcmp(key, "provider") == 0) printf("%s\n", cfg.provider);
        else if (strcmp(key, "profile") == 0) printf("%s\n", cfg.profile);
        else if (strcmp(key, "effort") == 0 || strcmp(key, "reasoning_effort") == 0) printf("%s\n", cfg.reasoning_effort[0] ? cfg.reasoning_effort : "auto");
        else if (strcmp(key, "service_tier") == 0) printf("%s\n", cfg.service_tier[0] ? cfg.service_tier : "auto");
        else if (strcmp(key, "model_reasoning_summary") == 0 || strcmp(key, "reasoning_summary") == 0) printf("%s\n", cfg.model_reasoning_summary[0] ? cfg.model_reasoning_summary : "auto");
        else if (strcmp(key, "sandbox") == 0 || strcmp(key, "sandbox_mode") == 0) printf("%s\n", ai_sandbox_mode_to_string(cfg.has_sandbox ? cfg.sandbox : AI_SANDBOX_WORKSPACE_WRITE));
        else if (strcmp(key, "approval") == 0 || strcmp(key, "approval_policy") == 0) printf("%s\n", ai_approval_policy_to_string(cfg.has_approval ? cfg.approval : AI_APPROVAL_ON_REQUEST));
        else if (strcmp(key, "web_search") == 0) printf("%s\n", (cfg.has_web_search && cfg.web_search) ? "true" : "false");
        else if (strcmp(key, "thinking") == 0 || strcmp(key, "enable_thinking") == 0 ||
                 strcmp(key, "features.thinking") == 0)
            printf("%s\n", (cfg.has_thinking && cfg.enable_thinking) ? "true" : "false");
        else if (strcmp(key, "bell") == 0) printf("%s\n", (cfg.has_bell && cfg.bell) ? "true" : "false");
        else if (strcmp(key, "tui_mouse_scroll") == 0) printf("%s\n", cfg.tui_mouse_scroll ? "true" : "false");
        else if (strcmp(key, "tui_theme") == 0 || strcmp(key, "tui.theme") == 0) printf("%s\n", cfg.tui_theme[0] ? cfg.tui_theme : "codex");
        else if (strcmp(key, "sandbox_network_access") == 0 ||
                 strcmp(key, "sandbox_workspace_write.network_access") == 0)
            printf("%s\n", (cfg.has_sandbox_network && cfg.sandbox_network_access) ? "true" : "false");
        else if (strcmp(key, "project_doc_max_bytes") == 0)
            printf("%d\n", cfg.project_doc_max_bytes > 0 ? cfg.project_doc_max_bytes : 32768);
        else if (strcmp(key, "model_verbosity") == 0)
            printf("%s\n", cfg.model_verbosity[0] ? cfg.model_verbosity : "default");
        else if (strcmp(key, "history_persistence") == 0 ||
                 strcmp(key, "history.persistence") == 0)
            printf("%s\n", cfg.history_disabled ? "none" : "save-all");
        else if (strcmp(key, "notify") == 0) printf("%s\n", cfg.notify_cmd);
        else if (strcmp(key, "max_turns") == 0) printf("%d\n", cfg.max_turns > 0 ? cfg.max_turns : AI_CODING_DEFAULT_MAX_TURNS);
        else if (strcmp(key, "auto_continue") == 0) printf("%s\n", cfg.auto_continue ? "true" : "false");
        else if (strcmp(key, "max_segments") == 0) printf("%d\n", cfg.max_segments > 0 ? cfg.max_segments : AI_CODING_DEFAULT_MAX_SEGMENTS);
        else if (strcmp(key, "task_timeout_sec") == 0) printf("%d\n", cfg.task_timeout_sec > 0 ? cfg.task_timeout_sec : 0);
        else if (strcmp(key, "task_token_budget") == 0) printf("%d\n", cfg.task_token_budget > 0 ? cfg.task_token_budget : 0);
        else if (strcmp(key, "task_cost_budget_usd") == 0) printf("%g\n", cfg.task_cost_budget_usd > 0.0 ? cfg.task_cost_budget_usd : 0.0);
        else if (strcmp(key, "max_history_images") == 0) printf("%zu\n", cfg.max_history_images);
        else if (strcmp(key, "max_history_image_mb") == 0) printf("%zu\n", cfg.max_history_image_mb);
        else if (strcmp(key, "context_window") == 0) printf("%d\n", cfg.context_window > 0 ? cfg.context_window : 128000);
        else if (strcmp(key, "auto_compact_pct") == 0) printf("%d\n", cfg.auto_compact_pct == 0 ? 80 : (cfg.auto_compact_pct < 0 ? 0 : cfg.auto_compact_pct));
        else if (strcmp(key, "env_policy") == 0 || strcmp(key, "shell_environment_policy") == 0) printf("%s\n", ai_env_policy_mode_to_string(cfg.env_policy.mode));
        else if (strcmp(key, "trust_level") == 0) printf("%s\n", cfg.workspace_trust_level[0] ? cfg.workspace_trust_level : "unset");
        else {
            fprintf(stderr, "Error: unknown config key: %s\n", key);
            return 1;
        }
        return 0;
    }

    if (strcmp(sub, "unset") == 0) {
        return coding_cli_config_cmd_unset(argc, argv);
    }

    if (strcmp(sub, "rules") == 0) {
        return coding_cli_config_cmd_rules(argc, argv);
    }

    if (strcmp(sub, "set") == 0) {
        return coding_cli_config_cmd_set(argc, argv);
    }

    const char* cwd = ".";
    const char* profile = NULL;
    bool        as_json = false;
    for (int i = arg_i; i < argc; i++) {
        if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
            cwd = argv[++i];
        } else if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--profile") == 0) &&
                   i + 1 < argc) {
            profile = argv[++i];
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = true;
        }
    }
    char ws_real[PATH_MAX];
    if (!realpath(cwd, ws_real)) {
        snprintf(ws_real, sizeof(ws_real), "%s", cwd);
    }

    if (strcmp(sub, "profiles") == 0) {
        char   paths[2][PATH_MAX + 64];
        size_t pc = 0;
        char   home_dir[PATH_MAX];
        if (coding_cli_get_pico_home(home_dir, sizeof(home_dir))) {
            snprintf(paths[pc++], sizeof(paths[0]), "%s/config.json", home_dir);
        }
        snprintf(paths[pc++], sizeof(paths[0]), "%s/.pico-agent/config.json", ws_real);
        bool any = false;
        for (size_t pi = 0; pi < pc; pi++) {
            char*         raw = coding_cli_read_file_text_simple(paths[pi]);
            csilk_json_t* doc = raw ? csilk_json_parse(raw) : NULL;
            free(raw);
            const csilk_json_t* profs = doc ? csilk_json_get_object(doc, "profiles") : NULL;
            if (profs && csilk_json_is_object(profs)) {
                size_t n = csilk_json_object_size(profs);
                for (size_t i = 0; i < n; i++) {
                    const char* k = csilk_json_object_key(profs, i);
                    if (k) {
                        printf("%s\n", k);
                        any = true;
                    }
                }
            }
            csilk_json_free(doc);
        }
        if (!any) {
            printf("No profiles defined.\n");
        }
        return 0;
    }

    pico_coding_config_t cfg;
    pico_coding_config_load(ws_real, profile, &cfg);
    char                           inst_paths[34][PATH_MAX];
    size_t                         inst_cnt = coding_discover_instruction_files(ws_real, inst_paths, 34);
    coding_skill_meta_t            skills[64];
    size_t                         skill_cnt = coding_skills_discover(ws_real, skills, 64);
    coding_local_mcp_server_info_t mcps[32];
    size_t                         mcp_cnt = coding_local_mcp_list_servers(ws_real, mcps, 32);

    if (as_json) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "workspace", ws_real);
        csilk_json_add_string(o, "profile", cfg.profile);
        csilk_json_add_string(o, "provider", cfg.provider);
        csilk_json_add_string(o, "model", cfg.model);
        csilk_json_add_string(o, "reasoning_effort", cfg.reasoning_effort);
        csilk_json_add_string(o, "service_tier", cfg.service_tier[0] ? cfg.service_tier : "auto");
        csilk_json_add_string(o, "model_reasoning_summary", cfg.model_reasoning_summary[0] ? cfg.model_reasoning_summary : "auto");
        csilk_json_add_string(o, "sandbox_mode", ai_sandbox_mode_to_string(cfg.has_sandbox ? cfg.sandbox : AI_SANDBOX_WORKSPACE_WRITE));
        csilk_json_add_string(o, "approval_policy", ai_approval_policy_to_string(cfg.has_approval ? cfg.approval : AI_APPROVAL_ON_REQUEST));
        csilk_json_add_bool(o, "web_search", cfg.has_web_search ? cfg.web_search : false);
        csilk_json_add_bool(o, "thinking", cfg.has_thinking && cfg.enable_thinking);
        csilk_json_add_int(o, "auto_compact_pct", cfg.auto_compact_pct == 0 ? 80 : (cfg.auto_compact_pct < 0 ? 0 : cfg.auto_compact_pct));
        csilk_json_add_bool(o, "bell", cfg.has_bell ? cfg.bell : false);
        csilk_json_add_bool(o, "tui_mouse_scroll", cfg.tui_mouse_scroll);
        csilk_json_add_string(o, "tui_theme", cfg.tui_theme[0] ? cfg.tui_theme : "codex");
        csilk_json_add_bool(o, "sandbox_network_access",
                            cfg.has_sandbox_network ? cfg.sandbox_network_access : false);
        csilk_json_add_int(o, "project_doc_max_bytes",
                           cfg.project_doc_max_bytes > 0 ? cfg.project_doc_max_bytes : 32768);
        csilk_json_add_string(o, "model_verbosity",
                              cfg.model_verbosity[0] ? cfg.model_verbosity : "default");
        csilk_json_add_string(o, "history_persistence",
                              cfg.history_disabled ? "none" : "save-all");
        csilk_json_add_string(o, "notify", cfg.notify_cmd);
        csilk_json_add_string(o, "env_policy", ai_env_policy_mode_to_string(cfg.env_policy.mode));
        csilk_json_add_int(o, "max_turns", cfg.max_turns > 0 ? cfg.max_turns : AI_CODING_DEFAULT_MAX_TURNS);
        csilk_json_add_bool(o, "auto_continue", cfg.auto_continue);
        csilk_json_add_int(o, "max_segments", cfg.max_segments > 0 ? cfg.max_segments : AI_CODING_DEFAULT_MAX_SEGMENTS);
        csilk_json_add_int(o, "task_timeout_sec", cfg.task_timeout_sec > 0 ? cfg.task_timeout_sec : 0);
        csilk_json_add_int(o, "task_token_budget", cfg.task_token_budget > 0 ? cfg.task_token_budget : 0);
        csilk_json_add_number(o, "task_cost_budget_usd", cfg.task_cost_budget_usd > 0.0 ? cfg.task_cost_budget_usd : 0.0);
        csilk_json_add_int(o, "max_history_images", (int64_t)cfg.max_history_images);
        csilk_json_add_int(o, "max_history_image_mb", (int64_t)cfg.max_history_image_mb);
        csilk_json_add_int(o, "context_window", cfg.context_window > 0 ? cfg.context_window : 128000);
        csilk_json_add_int(o, "exec_policy_rules", (int64_t)cfg.exec_rule_count);
        csilk_json_add_string(o, "trust_level", cfg.workspace_trust_level[0] ? cfg.workspace_trust_level : "unset");
        csilk_json_add_bool(o, "requirements_enforced", cfg.requirements_enforced);
        csilk_json_add_string(o, "requirements_path", cfg.requirements_path);
        csilk_json_t* larr = csilk_json_array();
        for (size_t li = 0; li < cfg.active_layer_count; li++) {
            csilk_json_t* lo = csilk_json_object();
            csilk_json_add_string(lo, "type", cfg.active_layer_types[li]);
            csilk_json_add_string(lo, "path", cfg.active_layer_paths[li]);
            csilk_json_array_append(larr, lo);
        }
        csilk_json_add_array(o, "layers", larr);
        csilk_json_add_int(o, "instruction_files", (int64_t)inst_cnt);
        csilk_json_add_int(o, "skills", (int64_t)skill_cnt);
        csilk_json_add_int(o, "mcp_servers", (int64_t)mcp_cnt);
        char* s = csilk_json_serialize_pretty(o, NULL);
        csilk_json_free(o);
        if (s) {
            printf("%s\n", s);
            free(s);
        }
        return 0;
    }

    printf("Effective config (%s):\n", ws_real);
    printf("  profile:           %s\n", cfg.profile[0] ? cfg.profile : "(default)");
    printf("  provider/model:    %s / %s\n",
           cfg.provider[0] ? cfg.provider : "(default)",
           cfg.model[0] ? cfg.model : "(default)");
    printf("  reasoning_effort:  %s\n", cfg.reasoning_effort[0] ? cfg.reasoning_effort : "auto");
    printf("  service_tier:      %s\n", cfg.service_tier[0] ? cfg.service_tier : "auto");
    printf("  reasoning_summary: %s\n", cfg.model_reasoning_summary[0] ? cfg.model_reasoning_summary : "auto");
    printf("  sandbox_mode:      %s\n",
           ai_sandbox_mode_to_string(cfg.has_sandbox ? cfg.sandbox : AI_SANDBOX_WORKSPACE_WRITE));
    printf("  approval_policy:   %s\n",
           ai_approval_policy_to_string(cfg.has_approval ? cfg.approval : AI_APPROVAL_ON_REQUEST));
    printf("  web_search:        %s\n", (cfg.has_web_search && cfg.web_search) ? "on" : "off");
    printf("  thinking:          %s\n", (cfg.has_thinking && cfg.enable_thinking) ? "on" : "off");
    printf("  auto_compact_pct:  %d\n",
           cfg.auto_compact_pct == 0 ? 80 : (cfg.auto_compact_pct < 0 ? 0 : cfg.auto_compact_pct));
    printf("  bell:              %s\n", (cfg.has_bell && cfg.bell) ? "on" : "off");
    printf("  tui_mouse_scroll:  %s\n", cfg.tui_mouse_scroll ? "on" : "off");
    printf("  tui_theme:         %s\n", cfg.tui_theme[0] ? cfg.tui_theme : "codex");
    printf("  sandbox_net:       %s\n", (cfg.has_sandbox_network && cfg.sandbox_network_access) ? "allow" : "blocked");
    printf("  doc_max_bytes:     %d\n", cfg.project_doc_max_bytes > 0 ? cfg.project_doc_max_bytes : 32768);
    printf("  model_verbosity:   %s\n", cfg.model_verbosity[0] ? cfg.model_verbosity : "default");
    printf("  history:           %s\n", cfg.history_disabled ? "none" : "save-all");
    printf("  notify:            %s\n", cfg.notify_cmd[0] ? cfg.notify_cmd : "(none)");
    printf("  env_policy:        %s\n", ai_env_policy_mode_to_string(cfg.env_policy.mode));
    printf("  max_turns:         %d\n", cfg.max_turns > 0 ? cfg.max_turns : AI_CODING_DEFAULT_MAX_TURNS);
    printf("  auto_continue:     %s\n", cfg.auto_continue ? "on" : "off");
    printf("  max_segments:      %d\n", cfg.max_segments > 0 ? cfg.max_segments : AI_CODING_DEFAULT_MAX_SEGMENTS);
    printf("  task_timeout_sec:  %d\n", cfg.task_timeout_sec > 0 ? cfg.task_timeout_sec : 0);
    printf("  task_token_budget: %d\n", cfg.task_token_budget > 0 ? cfg.task_token_budget : 0);
    printf("  task_cost_usd:     %g\n", cfg.task_cost_budget_usd > 0.0 ? cfg.task_cost_budget_usd : 0.0);
    printf("  hist_images:       %zu\n", cfg.max_history_images);
    printf("  hist_image_mb:     %zu\n", cfg.max_history_image_mb);
    printf("  context_window:    %d\n", cfg.context_window > 0 ? cfg.context_window : 128000);
    printf("  exec_policy_rules: %zu\n", cfg.exec_rule_count);
    printf("  trust_level:       %s\n", cfg.workspace_trust_level[0] ? cfg.workspace_trust_level : "unset");
    printf("  requirements:      %s%s%s\n",
           cfg.requirements_enforced ? "enforced (" : "none",
           cfg.requirements_enforced ? cfg.requirements_path : "",
           cfg.requirements_enforced ? ")" : "");
    printf("  layers:            %zu\n", cfg.active_layer_count);
    for (size_t li = 0; li < cfg.active_layer_count; li++) {
        printf("    - [%s] %s\n", cfg.active_layer_types[li], cfg.active_layer_paths[li]);
    }
    printf("  instruction_files: %zu\n", inst_cnt);
    printf("  skills:            %zu\n", skill_cnt);
    printf("  mcp_servers:       %zu\n", mcp_cnt);
    return 0;
}

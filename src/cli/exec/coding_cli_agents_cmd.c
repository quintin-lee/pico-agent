#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config.h"
#include "cli/config/coding_config_priv.h"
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
pico_cli_run_agents(int argc, char** argv)
{
    const char* sub = "list";
    int         start = 0;
    if (argc > 0 && argv[0][0] != '-') {
        sub = argv[0];
        start = 1;
    }

    const char*       cwd = ".";
    const char*       target = NULL;
    const char*       desc = NULL;
    const char*       when_to_use = NULL;
    const char*       triggers = NULL;
    const char*       auto_mode_arg = NULL;
    ai_sandbox_mode_t mode = AI_SANDBOX_READ_ONLY;
    bool              workspace = false;
    bool              json_out = false;

    for (int i = start; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage:\n"
                   "  pico-agent agents [list] [-C <dir>] [--json]\n"
                   "  pico-agent agents show <name> [-C <dir>] [--json]\n"
                   "  pico-agent agents create <name> [-C <dir>] [--workspace] [--mode read-only|workspace-write] [--description <text>] [--when-to-use <text>] [--triggers <csv>]\n"
                   "  pico-agent agents auto [off|auto|aggressive] [-C <dir>] [--workspace] [--json]\n"
                   "  pico-agent agents route <task> [-C <dir>] [--auto-mode off|auto|aggressive] [--json]\n");
            return 0;
        } else if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0) && i + 1 < argc) {
            cwd = argv[++i];
        } else if (strcmp(a, "--workspace") == 0) {
            workspace = true;
        } else if (strcmp(a, "--mode") == 0 && i + 1 < argc) {
            mode = ai_sandbox_mode_from_string(argv[++i]);
        } else if (strcmp(a, "--description") == 0 && i + 1 < argc) {
            desc = argv[++i];
        } else if (strcmp(a, "--when-to-use") == 0 && i + 1 < argc) {
            when_to_use = argv[++i];
        } else if (strcmp(a, "--triggers") == 0 && i + 1 < argc) {
            triggers = argv[++i];
        } else if (strcmp(a, "--auto-mode") == 0 && i + 1 < argc) {
            auto_mode_arg = argv[++i];
        } else if (strcmp(a, "--json") == 0) {
            json_out = true;
        } else if (!target) {
            target = a;
        } else {
            fprintf(stderr, "Error: unknown option '%s'\n", a);
            return 1;
        }
    }

    char ws_real[PATH_MAX];
    if (!realpath(cwd, ws_real)) {
        snprintf(ws_real, sizeof(ws_real), "%s", cwd);
    }

    if (strcmp(sub, "auto") == 0) {
        if (target && target[0]) {
            if (!coding_subagent_auto_mode_is_valid(target)) {
                fprintf(stderr, "Error: invalid auto mode '%s' (expected off|auto|aggressive)\n", target);
                return 1;
            }
            const char* norm =
                coding_subagent_auto_mode_to_string(coding_subagent_auto_mode_from_string(target));
            char err[256] = {0};
            if (pico_coding_config_set_subagent_auto_mode(
                    norm, workspace, ws_real, err, sizeof(err)) != 0) {
                fprintf(stderr, "Error: %s\n", err[0] ? err : "failed to persist subagents.auto_mode");
                return 1;
            }
            if (json_out) {
                csilk_json_t* o = csilk_json_object();
                csilk_json_add_bool(o, "ok", true);
                csilk_json_add_string(o, "auto_mode", norm);
                csilk_json_add_string(o, "scope", workspace ? "workspace" : "user");
                char* s = csilk_json_serialize(o, NULL);
                csilk_json_free(o);
                if (s) {
                    printf("%s\n", s);
                    free(s);
                }
            } else {
                printf("Set subagents.auto_mode=%s (%s)\n", norm, workspace ? "workspace" : "user");
            }
            return 0;
        }
        pico_coding_config_t cfg;
        pico_coding_config_load(ws_real, NULL, &cfg);
        const char* cur = cfg.has_subagent_auto_mode ? cfg.subagent_auto_mode : "auto";
        if (json_out) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "auto_mode", cur);
            char* s = csilk_json_serialize(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
        } else {
            printf("subagents.auto_mode = %s\n", cur);
        }
        return 0;
    }

    if (strcmp(sub, "route") == 0) {
        if (!target || !target[0]) {
            fprintf(stderr, "Error: task text is required\n");
            return 1;
        }
        pico_coding_config_t cfg;
        pico_coding_config_load(ws_real, NULL, &cfg);
        coding_subagent_auto_mode_t eff_auto =
            (auto_mode_arg && auto_mode_arg[0])
                ? coding_subagent_auto_mode_from_string(auto_mode_arg)
                : (cfg.has_subagent_auto_mode
                       ? coding_subagent_auto_mode_from_string(cfg.subagent_auto_mode)
                       : CODING_SUBAGENT_AUTO_BALANCED);
        if (auto_mode_arg && auto_mode_arg[0] && !coding_subagent_auto_mode_is_valid(auto_mode_arg)) {
            fprintf(stderr, "Error: invalid --auto-mode '%s' (expected off|auto|aggressive)\n", auto_mode_arg);
            return 1;
        }
        coding_subagent_route_input_t rin = {
            .workspace_root = ws_real,
            .user_prompt = target,
            .parent_sandbox = cfg.has_sandbox ? cfg.sandbox : AI_SANDBOX_WORKSPACE_WRITE,
            .parent_approval = cfg.has_approval ? cfg.approval : AI_APPROVAL_ON_REQUEST,
            .auto_mode = eff_auto,
            .subagent_depth = 0,
        };
        coding_subagent_route_t route;
        coding_subagent_route_task(&rin, &route);
        if (json_out) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_bool(o, "should_delegate", route.should_delegate);
            csilk_json_add_string(o, "strategy", coding_subagent_strategy_to_string(route.strategy));
            csilk_json_add_number(o, "confidence", (double)route.confidence);
            csilk_json_add_string(o, "recommended_role", route.recommended_role);
            csilk_json_add_string(o, "secondary_role", route.secondary_role);
            csilk_json_add_string(o, "recommended_mode", ai_sandbox_mode_to_string(route.recommended_mode));
            csilk_json_add_bool(o, "write_capable", route.write_capable);
            csilk_json_add_bool(o, "fork_context", route.fork_context);
            csilk_json_add_string(o, "matched_signals", route.matched_signals);
            csilk_json_add_string(o, "reason", route.reason);
            csilk_json_add_string(o, "auto_mode", coding_subagent_auto_mode_to_string(eff_auto));
            char* s = csilk_json_serialize(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
        } else {
            printf("Auto mode:       %s\n", coding_subagent_auto_mode_to_string(eff_auto));
            printf("Should delegate: %s\n", route.should_delegate ? "yes" : "no");
            printf("Strategy:        %s\n", coding_subagent_strategy_to_string(route.strategy));
            printf("Role:            %s%s%s\n",
                   route.recommended_role,
                   route.secondary_role[0] ? " + " : "",
                   route.secondary_role[0] ? route.secondary_role : "");
            printf("Sandbox mode:    %s (write_capable=%s)\n",
                   ai_sandbox_mode_to_string(route.recommended_mode),
                   route.write_capable ? "yes" : "no");
            printf("Confidence:      %d%%\n", route.confidence);
            if (route.matched_signals[0]) {
                printf("Signals:         %s\n", route.matched_signals);
            }
            printf("Reason:          %s\n", route.reason);
        }
        return 0;
    }

    if (strcmp(sub, "create") == 0) {
        if (!target || !target[0]) {
            fprintf(stderr, "Error: agent name is required\n");
            return 1;
        }
        char out_path[PATH_MAX] = {0};
        char err[256] = {0};
        if (coding_subagent_create_def_file_ex(ws_real,
                                               workspace,
                                               target,
                                               desc,
                                               when_to_use,
                                               triggers,
                                               mode,
                                               out_path,
                                               sizeof(out_path),
                                               err,
                                               sizeof(err)) != 0) {
            fprintf(stderr, "Error: %s\n", err[0] ? err : "failed to create agent definition");
            return 1;
        }
        printf("Created agent definition: %s\n", out_path);
        return 0;
    }

    if (strcmp(sub, "show") == 0) {
        if (!target || !target[0]) {
            fprintf(stderr, "Error: agent name is required\n");
            return 1;
        }
        coding_subagent_def_t def;
        if (!coding_subagent_find_def(ws_real, target, &def)) {
            fprintf(stderr, "Error: agent definition '%s' not found\n", target);
            return 1;
        }
        if (json_out) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "name", def.name);
            csilk_json_add_string(o, "source", def.source);
            csilk_json_add_string(o, "mode", ai_sandbox_mode_to_string(def.mode));
            csilk_json_add_string(o, "description", def.description);
            if (def.when_to_use[0]) {
                csilk_json_add_string(o, "when_to_use", def.when_to_use);
            }
            if (def.triggers[0]) {
                csilk_json_add_string(o, "triggers", def.triggers);
            }
            csilk_json_add_bool(o, "auto_invoke", def.auto_invoke);
            if (def.model[0]) {
                csilk_json_add_string(o, "model", def.model);
            }
            if (def.reasoning_effort[0]) {
                csilk_json_add_string(o, "reasoning_effort", def.reasoning_effort);
            }
            csilk_json_add_number(o, "max_turns", (double)def.max_turns);
            if (def.tools[0]) {
                csilk_json_add_string(o, "tools", def.tools);
            }
            if (def.disallowed_tools[0]) {
                csilk_json_add_string(o, "disallowed_tools", def.disallowed_tools);
            }
            if (def.path[0]) {
                csilk_json_add_string(o, "path", def.path);
            }
            csilk_json_add_string(o, "system_prompt", def.system_prompt);
            char* s = csilk_json_serialize(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
        } else {
            printf("Name:        %s (%s)\n", def.name, def.source);
            printf("Mode:        %s\n", ai_sandbox_mode_to_string(def.mode));
            printf("Auto invoke: %s\n", def.auto_invoke ? "yes" : "no");
            printf("Max turns:   %d\n", def.max_turns);
            if (def.when_to_use[0]) {
                printf("When to use: %s\n", def.when_to_use);
            }
            if (def.triggers[0]) {
                printf("Triggers:    %s\n", def.triggers);
            }
            if (def.model[0]) {
                printf("Model:       %s\n", def.model);
            }
            if (def.reasoning_effort[0]) {
                printf("Effort:      %s\n", def.reasoning_effort);
            }
            if (def.tools[0]) {
                printf("Tools:       %s\n", def.tools);
            }
            if (def.disallowed_tools[0]) {
                printf("Disallowed:  %s\n", def.disallowed_tools);
            }
            if (def.path[0]) {
                printf("Path:        %s\n", def.path);
            }
            printf("Description: %s\n\n%s\n", def.description, def.system_prompt);
        }
        return 0;
    }

    if (strcmp(sub, "list") != 0) {
        fprintf(stderr, "Error: unknown agents subcommand '%s' (expected list|show|create|auto|route)\n", sub);
        return 1;
    }

    pico_coding_config_t lcfg;
    pico_coding_config_load(ws_real, NULL, &lcfg);
    const char* cur_auto = lcfg.has_subagent_auto_mode ? lcfg.subagent_auto_mode : "auto";

    coding_subagent_def_t defs[32];
    size_t                n = coding_subagent_discover_defs(ws_real, defs, 32);
    if (json_out) {
        csilk_json_t* arr = csilk_json_array();
        for (size_t i = 0; i < n; i++) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "name", defs[i].name);
            csilk_json_add_string(o, "source", defs[i].source);
            csilk_json_add_string(o, "mode", ai_sandbox_mode_to_string(defs[i].mode));
            csilk_json_add_string(o, "description", defs[i].description);
            if (defs[i].when_to_use[0]) {
                csilk_json_add_string(o, "when_to_use", defs[i].when_to_use);
            }
            if (defs[i].triggers[0]) {
                csilk_json_add_string(o, "triggers", defs[i].triggers);
            }
            csilk_json_add_bool(o, "auto_invoke", defs[i].auto_invoke);
            csilk_json_add_number(o, "max_turns", (double)defs[i].max_turns);
            if (defs[i].tools[0]) {
                csilk_json_add_string(o, "tools", defs[i].tools);
            }
            if (defs[i].path[0]) {
                csilk_json_add_string(o, "path", defs[i].path);
            }
            csilk_json_array_append(arr, o);
        }
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_string(res, "auto_mode", cur_auto);
        csilk_json_add_array(res, "agents", arr);
        char* s = csilk_json_serialize(res, NULL);
        csilk_json_free(res);
        if (s) {
            printf("%s\n", s);
            free(s);
        }
    } else {
        printf("Available subagent definitions (%zu, auto_mode=%s):\n", n, cur_auto);
        for (size_t i = 0; i < n; i++) {
            printf("  %-14s  [%-9s]  %-15s  %s%s\n",
                   defs[i].name,
                   defs[i].source,
                   ai_sandbox_mode_to_string(defs[i].mode),
                   defs[i].auto_invoke ? "" : "[manual] ",
                   defs[i].description);
        }
    }
    return 0;
}

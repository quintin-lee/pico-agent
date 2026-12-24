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
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent config unset <key> [--workspace] [-C <dir>]\n");
            return 1;
        }
        const char* key = argv[1];
        const char* cwd = ".";
        bool        use_ws = false;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--workspace") == 0) {
                use_ws = true;
            } else if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char base_dir[PATH_MAX + 32];
        if (use_ws) {
            char ws_real[PATH_MAX];
            if (!realpath(cwd, ws_real)) {
                fprintf(stderr, "Error: workspace directory does not exist: %s\n", cwd);
                return 1;
            }
            snprintf(base_dir, sizeof(base_dir), "%s/.pico-agent", ws_real);
        } else if (!coding_cli_get_pico_home(base_dir, sizeof(base_dir))) {
            return 1;
        }
        char cfg_path[PATH_MAX + 64];
        snprintf(cfg_path, sizeof(cfg_path), "%s/config.json", base_dir);
        char*         raw = coding_cli_read_file_text_simple(cfg_path);
        csilk_json_t* doc = raw ? csilk_json_parse(raw) : NULL;
        free(raw);
        if (!doc || !csilk_json_is_object(doc)) {
            csilk_json_free(doc);
            printf("Key '%s' not set.\n", key);
            return 0;
        }
        csilk_json_t* next = csilk_json_object();
        bool          removed = false;
        size_t        n = csilk_json_object_size(doc);
        for (size_t i = 0; i < n; i++) {
            const char*         k = csilk_json_object_key(doc, i);
            const csilk_json_t* v = csilk_json_object_val(doc, i);
            if (!k || !v) {
                continue;
            }
            if (strcmp(k, key) == 0 ||
                (strcmp(key, "env_policy") == 0 && strcmp(k, "shell_environment_policy") == 0)) {
                removed = true;
                continue;
            }
            csilk_json_t* cp = csilk_json_copy(v);
            if (cp) {
                csilk_json_add_object(next, k, cp);
            }
        }
        csilk_json_free(doc);
        size_t slen = 0;
        char*  s = csilk_json_serialize_pretty(next, &slen);
        csilk_json_free(next);
        if (removed && s) {
            (void)coding_cli_write_output_file_atomic(cfg_path, s);
        }
        free(s);
        printf(removed ? "Unset %s in %s\n" : "Key '%s' was not set in %s\n", key, cfg_path);
        return 0;
    }

    if (strcmp(sub, "rules") == 0) {
        const char* rsub = (argc > 1 && argv[1][0] != '-') ? argv[1] : "list";
        if (strcmp(rsub, "add") == 0) {
            if (argc < 4) {
                fprintf(stderr, "Usage: pico-agent config rules add <allow|prompt|forbid> <prefix> [--workspace] [-C <dir>]\n");
                return 1;
            }
            const char* act_s = argv[2];
            const char* prefix = argv[3];
            ai_exec_rule_action_t act = AI_EXEC_RULE_NONE;
            if (strcasecmp(act_s, "allow") == 0) act = AI_EXEC_RULE_ALLOW;
            else if (strcasecmp(act_s, "prompt") == 0) act = AI_EXEC_RULE_PROMPT;
            else if (strcasecmp(act_s, "forbid") == 0 || strcasecmp(act_s, "deny") == 0) act = AI_EXEC_RULE_FORBID;
            if (act == AI_EXEC_RULE_NONE) {
                fprintf(stderr, "Error: invalid rule action '%s' (expected allow|prompt|forbid)\n", act_s);
                return 1;
            }
            bool        use_ws = false;
            const char* cwd = ".";
            for (int i = 4; i < argc; i++) {
                if (strcmp(argv[i], "--workspace") == 0) use_ws = true;
                else if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) cwd = argv[++i];
            }
            char err_buf[256] = {0};
            if (pico_coding_config_persist_exec_rule(prefix, act, use_ws, cwd, err_buf, sizeof(err_buf)) != 0) {
                fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to add rule");
                return 1;
            }
            printf("Added exec_policy rule: %s %s\n", act_s, prefix);
            return 0;
        }
        if (strcmp(rsub, "remove") == 0 || strcmp(rsub, "rm") == 0) {
            if (argc < 3) {
                fprintf(stderr, "Usage: pico-agent config rules remove <prefix> [--workspace] [-C <dir>]\n");
                return 1;
            }
            const char* prefix = argv[2];
            bool        use_ws = false;
            const char* cwd = ".";
            for (int i = 3; i < argc; i++) {
                if (strcmp(argv[i], "--workspace") == 0) use_ws = true;
                else if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) cwd = argv[++i];
            }
            char err_buf[256] = {0};
            if (pico_coding_config_remove_exec_rule(prefix, use_ws, cwd, err_buf, sizeof(err_buf)) != 0) {
                fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to remove rule");
                return 1;
            }
            printf("Removed exec_policy rule: %s\n", prefix);
            return 0;
        }
        const char* cwd = ".";
        for (int i = (strcmp(rsub, "list") == 0 ? 2 : 1); i < argc; i++) {
            if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        pico_coding_config_t cfg;
        pico_coding_config_load(ws_real, NULL, &cfg);
        if (cfg.exec_rule_count == 0) {
            printf("No exec_policy rules configured.\n");
            return 0;
        }
        for (size_t i = 0; i < cfg.exec_rule_count; i++) {
            const char* a = cfg.exec_rules[i].action == AI_EXEC_RULE_ALLOW ? "allow" :
                            (cfg.exec_rules[i].action == AI_EXEC_RULE_FORBID ? "forbid" : "prompt");
            printf("%-8s %s\n", a, cfg.exec_rules[i].prefix);
        }
        return 0;
    }

    if (strcmp(sub, "set") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: pico-agent config set <key> <value> [--workspace] [-C <dir>]\n");
            return 1;
        }
        const char* key = argv[1];
        const char* val = argv[2];
        const char* cwd = ".";
        bool        use_ws = false;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--workspace") == 0) {
                use_ws = true;
            } else if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) &&
                       i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        pico_coding_config_t tmp;
        memset(&tmp, 0, sizeof(tmp));
        char kv[640];
        snprintf(kv, sizeof(kv), "%s=%s", key, val);
        if (pico_coding_config_apply_override(&tmp, kv) != 0) {
            fprintf(stderr, "Error: invalid config key/value: %s=%s\n", key, val);
            return 1;
        }

        char base_dir[PATH_MAX + 32];
        if (use_ws) {
            char ws_real[PATH_MAX];
            if (!realpath(cwd, ws_real)) {
                fprintf(stderr, "Error: workspace directory does not exist: %s\n", cwd);
                return 1;
            }
            snprintf(base_dir, sizeof(base_dir), "%s/.pico-agent", ws_real);
        } else {
            if (!coding_cli_get_pico_home(base_dir, sizeof(base_dir))) {
                fprintf(stderr, "Error: cannot resolve PICO_AGENT_HOME\n");
                return 1;
            }
        }
        if (coding_cli_ensure_dir(base_dir) != 0) {
            fprintf(stderr, "Error: failed to create %s\n", base_dir);
            return 1;
        }
        char cfg_path[PATH_MAX + 64];
        snprintf(cfg_path, sizeof(cfg_path), "%s/config.json", base_dir);

        char*         raw = coding_cli_read_file_text_simple(cfg_path);
        csilk_json_t* doc = raw ? csilk_json_parse(raw) : NULL;
        free(raw);
        if (!doc || !csilk_json_is_object(doc)) {
            csilk_json_free(doc);
            doc = csilk_json_object();
        }
        csilk_json_t* next = csilk_json_object();
        const char*   canon_store_key =
            (strcmp(key, "tui.theme") == 0 || strcmp(key, "tui_theme") == 0)
                ? "tui_theme"
                : key;
        size_t        n = csilk_json_object_size(doc);
        for (size_t i = 0; i < n; i++) {
            const char*         k = csilk_json_object_key(doc, i);
            const csilk_json_t* v = csilk_json_object_val(doc, i);
            if (!k || !v || strcmp(k, key) == 0 || strcmp(k, canon_store_key) == 0) {
                continue;
            }
            csilk_json_t* cp = csilk_json_copy(v);
            if (cp) {
                csilk_json_add_object(next, k, cp);
            }
        }
        csilk_json_free(doc);

        if (strcmp(key, "max_turns") == 0 || strcmp(key, "context_window") == 0 ||
            strcmp(key, "auto_compact_pct") == 0 || strcmp(key, "project_doc_max_bytes") == 0) {
            csilk_json_add_int(next, key, atoi(val));
        } else if (strcmp(key, "web_search") == 0 || strcmp(key, "bell") == 0 ||
                   strcmp(key, "thinking") == 0 || strcmp(key, "enable_thinking") == 0 ||
                   strcmp(key, "tui_mouse_scroll") == 0 ||
                   strcmp(key, "sandbox_network_access") == 0 ||
                   strcmp(key, "sandbox_workspace_write.network_access") == 0) {
            bool bv = (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 ||
                       strcasecmp(val, "on") == 0);
            const char* store_key = (strcmp(key, "sandbox_workspace_write.network_access") == 0)
                                        ? "sandbox_network_access"
                                        : key;
            csilk_json_add_bool(next, store_key, bv);
        } else if (strcmp(key, "tui.theme") == 0 || strcmp(key, "tui_theme") == 0) {
            csilk_json_add_string(next, "tui_theme", tmp.tui_theme[0] ? tmp.tui_theme : "codex");
        } else if (strcmp(key, "history.persistence") == 0) {
            csilk_json_add_string(next, "history_persistence", val);
        } else if (strcmp(key, "env_policy") == 0 || strcmp(key, "shell_environment_policy") == 0) {
            csilk_json_t* ep = csilk_json_object();
            csilk_json_add_string(ep, "inherit", ai_env_policy_mode_to_string(tmp.env_policy.mode));
            csilk_json_add_object(next, "shell_environment_policy", ep);
        } else {
            csilk_json_add_string(next, key, val);
        }

        size_t slen = 0;
        char*  s = csilk_json_serialize_pretty(next, &slen);
        csilk_json_free(next);
        if (!s) {
            return 1;
        }
        int wrc = coding_cli_write_output_file_atomic(cfg_path, s);
        free(s);
        if (wrc != 0) {
            fprintf(stderr, "Error: failed to write %s\n", cfg_path);
            return 1;
        }
        printf("Updated %s: %s = %s\n", cfg_path, key, val);
        return 0;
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

static const char*
exec_rule_action_str_cli(ai_exec_rule_action_t act)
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

int
pico_cli_run_execpolicy(int argc, char** argv)
{
    if (argc < 1 || strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0) {
        printf("Usage:\n"
               "  pico-agent execpolicy check [-C <dir>] [-s <sandbox>] [-a <approval>] "
               "[--allow-network] [--rules <file>]... [--rule <allow|prompt|forbid>:<prefix>]... [--json] -- <command...>\n"
               "  pico-agent execpolicy validate [-C <dir>] [--rules <file>]... [--json]\n");
        return argc < 1 ? 1 : 0;
    }
    if (strcmp(argv[0], "validate") == 0 || strcmp(argv[0], "test") == 0) {
        const char* cwd = ".";
        bool        json_out = false;
        const char* files[64];
        size_t      file_cnt = 0;
        for (int i = 1; i < argc; i++) {
            const char* a = argv[i];
            if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
                printf("Usage: pico-agent execpolicy validate [-C <dir>] [--rules <file>]... [--json]\n");
                return 0;
            } else if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if (strcmp(a, "--json") == 0) {
                json_out = true;
            } else if ((strcmp(a, "--rules") == 0 || strcmp(a, "--rules-file") == 0) && i + 1 < argc) {
                if (file_cnt < 64) files[file_cnt++] = argv[++i];
                else i++;
            }
        }
        char discovered[64][PATH_MAX];
        if (file_cnt == 0) {
            char ws_real[PATH_MAX];
            if (!realpath(cwd, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", cwd);
            char dirs[3][PATH_MAX + 32];
            size_t dcnt = 0;
            char ph[PATH_MAX];
            if (coding_cli_get_pico_home(ph, sizeof(ph))) {
                if (snprintf(dirs[dcnt], sizeof(dirs[0]), "%s/rules", ph) < (int)sizeof(dirs[0])) {
                    dcnt++;
                }
            }
            if (snprintf(dirs[dcnt], sizeof(dirs[0]), "%s/.codex/rules", ws_real) < (int)sizeof(dirs[0])) {
                dcnt++;
            }
            if (snprintf(dirs[dcnt], sizeof(dirs[0]), "%s/.pico-agent/rules", ws_real) < (int)sizeof(dirs[0])) {
                dcnt++;
            }
            for (size_t di = 0; di < dcnt && file_cnt < 64; di++) {
                DIR* dp = opendir(dirs[di]);
                if (!dp) continue;
                struct dirent* ent;
                while ((ent = readdir(dp)) != NULL && file_cnt < 64) {
                    size_t ln = strlen(ent->d_name);
                    if (ln > 6 && strcmp(ent->d_name + ln - 6, ".rules") == 0) {
                        if (snprintf(discovered[file_cnt], PATH_MAX, "%.3800s/%.255s", dirs[di], ent->d_name) < PATH_MAX) {
                            files[file_cnt] = discovered[file_cnt];
                            file_cnt++;
                        }
                    }
                }
                closedir(dp);
            }
        }
        size_t total_rules = 0, total_passed = 0, total_failed = 0;
        char   first_err[512] = {0};
        for (size_t fi = 0; fi < file_cnt; fi++) {
            size_t r = 0, p = 0, f = 0;
            char   eb[256] = {0};
            int    rc = coding_exec_policy_validate_rules_file(files[fi], &r, &p, &f, eb, sizeof(eb));
            total_rules += r;
            total_passed += p;
            if (rc != 0 && f == 0) {
                total_failed++;
            } else {
                total_failed += f;
            }
            if (rc != 0 && !first_err[0]) {
                snprintf(first_err, sizeof(first_err), "%s", eb[0] ? eb : "validation failed");
            }
        }
        bool ok = (total_failed == 0);
        if (json_out) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_bool(o, "ok", ok);
            csilk_json_add_int(o, "files", (int64_t)file_cnt);
            csilk_json_add_int(o, "rules", (int64_t)total_rules);
            csilk_json_add_int(o, "passed", (int64_t)total_passed);
            csilk_json_add_int(o, "failed", (int64_t)total_failed);
            csilk_json_add_string(o, "error", first_err);
            char* s = csilk_json_serialize_pretty(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
        } else if (ok) {
            printf("OK: validated %zu rule(s), %zu check(s) passed across %zu file(s)\n",
                   total_rules,
                   total_passed,
                   file_cnt);
        } else {
            fprintf(stderr, "FAILED: %zu check(s) failed (%s)\n",
                    total_failed,
                    first_err[0] ? first_err : "rules validation error");
        }
        return ok ? 0 : 1;
    }
    if (strcmp(argv[0], "check") != 0) {
        fprintf(stderr, "Error: unknown execpolicy subcommand '%s' (expected 'check' or 'validate')\n", argv[0]);
        return 1;
    }

    const char*           cwd = ".";
    ai_sandbox_mode_t     sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    bool                  has_sandbox = false;
    ai_approval_policy_t  approval = AI_APPROVAL_ON_REQUEST;
    bool                  has_approval = false;
    bool                  allow_network = false;
    bool                  ignore_rules = false;
    bool                  json_out = false;
    ai_exec_policy_rule_t inline_rules[AI_MAX_EXEC_POLICY_RULES];
    size_t                inline_cnt = 0;
    int                   cmd_idx = -1;

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--") == 0) {
            cmd_idx = i + 1;
            break;
        } else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage: pico-agent execpolicy check [-C <dir>] [-s <sandbox>] [-a <approval>] "
                   "[--allow-network] [--rules <file>]... [--rule <allow|prompt|forbid>:<prefix>]... [--json] -- <command...>\n");
            return 0;
        } else if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0) && i + 1 < argc) {
            cwd = argv[++i];
        } else if ((strcmp(a, "-s") == 0 || strcmp(a, "--sandbox") == 0) && i + 1 < argc) {
            sandbox = ai_sandbox_mode_from_string(argv[++i]);
            has_sandbox = true;
        } else if ((strcmp(a, "-a") == 0 || strcmp(a, "--approval") == 0) && i + 1 < argc) {
            approval = ai_approval_policy_from_string(argv[++i]);
            has_approval = true;
        } else if (strcmp(a, "--allow-network") == 0) {
            allow_network = true;
        } else if (strcmp(a, "--ignore-rules") == 0) {
            ignore_rules = true;
        } else if (strcmp(a, "--json") == 0) {
            json_out = true;
        } else if ((strcmp(a, "--rules") == 0 || strcmp(a, "--rules-file") == 0) && i + 1 < argc) {
            const char* rpath = argv[++i];
            if (inline_cnt < AI_MAX_EXEC_POLICY_RULES) {
                inline_cnt += coding_exec_policy_parse_rules_file(
                    rpath, inline_rules + inline_cnt, AI_MAX_EXEC_POLICY_RULES - inline_cnt);
            }
        } else if (strcmp(a, "--rule") == 0 && i + 1 < argc) {
            const char* spec = argv[++i];
            const char* colon = strchr(spec, ':');
            if (!colon || colon == spec || !colon[1] || inline_cnt >= AI_MAX_EXEC_POLICY_RULES) {
                fprintf(stderr, "Error: invalid --rule '%s' (expected allow|prompt|forbid:<prefix>)\n", spec);
                return 1;
            }
            size_t alen = (size_t)(colon - spec);
            ai_exec_rule_action_t act = AI_EXEC_RULE_NONE;
            if (alen == 5 && strncasecmp(spec, "allow", 5) == 0) {
                act = AI_EXEC_RULE_ALLOW;
            } else if (alen == 6 && strncasecmp(spec, "prompt", 6) == 0) {
                act = AI_EXEC_RULE_PROMPT;
            } else if (alen == 6 && strncasecmp(spec, "forbid", 6) == 0) {
                act = AI_EXEC_RULE_FORBID;
            } else {
                fprintf(stderr, "Error: invalid rule action in '%s'\n", spec);
                return 1;
            }
            inline_rules[inline_cnt].action = act;
            inline_rules[inline_cnt].justification[0] = '\0';
            snprintf(inline_rules[inline_cnt].prefix, sizeof(inline_rules[0].prefix), "%s", colon + 1);
            inline_cnt++;
        } else {
            cmd_idx = i;
            break;
        }
    }

    if (cmd_idx < 0 || cmd_idx >= argc) {
        fprintf(stderr, "Error: command is required after `execpolicy check`\n");
        return 1;
    }

    char   cmd_buf[2048];
    size_t pos = 0;
    cmd_buf[0] = '\0';
    for (int i = cmd_idx; i < argc && pos + 2 < sizeof(cmd_buf); i++) {
        if (i > cmd_idx) {
            cmd_buf[pos++] = ' ';
        }
        const char* tok = argv[i];
        bool needs_quote = (argc - cmd_idx > 1) && (tok[0] == '\0' || strpbrk(tok, " \t\n'\"") != NULL);
        if (needs_quote) {
            if (pos + 2 < sizeof(cmd_buf)) {
                cmd_buf[pos++] = '\'';
            }
            for (const char* q = tok; *q && pos + 2 < sizeof(cmd_buf); q++) {
                if (*q == '\'') {
                    if (pos + 5 < sizeof(cmd_buf)) {
                        memcpy(cmd_buf + pos, "'\\''", 4);
                        pos += 4;
                    } else {
                        break;
                    }
                } else {
                    cmd_buf[pos++] = *q;
                }
            }
            if (pos + 1 < sizeof(cmd_buf)) {
                cmd_buf[pos++] = '\'';
            }
            cmd_buf[pos] = '\0';
        } else {
            size_t alen = strlen(tok);
            size_t take = alen < sizeof(cmd_buf) - pos - 1 ? alen : sizeof(cmd_buf) - pos - 1;
            memcpy(cmd_buf + pos, tok, take);
            pos += take;
            cmd_buf[pos] = '\0';
        }
    }

    pico_coding_config_t cfg;
    pico_coding_config_load_opts_t lopts = {0};
    pico_coding_config_get_default_load_opts(&lopts);
    if (ignore_rules) {
        lopts.ignore_rules = true;
    }
    (void)pico_coding_config_load_ex(cwd, NULL, &lopts, &cfg, NULL, 0);
    if (!has_sandbox && cfg.has_sandbox) {
        sandbox = cfg.sandbox;
    }
    if (!has_approval && cfg.has_approval) {
        approval = cfg.approval;
    }
    ai_exec_policy_rule_t merged[AI_MAX_EXEC_POLICY_RULES];
    size_t                mcnt = 0;
    for (size_t i = 0; i < cfg.exec_rule_count && mcnt < AI_MAX_EXEC_POLICY_RULES; i++) {
        merged[mcnt++] = cfg.exec_rules[i];
    }
    for (size_t i = 0; i < inline_cnt && mcnt < AI_MAX_EXEC_POLICY_RULES; i++) {
        merged[mcnt++] = inline_rules[i];
    }
    coding_exec_policy_set_rules(merged, mcnt);

    csilk_json_t* args = csilk_json_object();
    csilk_json_add_string(args, "command", cmd_buf);
    csilk_json_add_bool(args, "allow_network", allow_network);
    coding_exec_policy_eval_t ev;
    coding_exec_policy_evaluate("shell_exec", args, sandbox, approval, NULL, &ev);
    csilk_json_free(args);
    coding_exec_policy_clear_rules();

    const char* decision = (ev.matched_rule == AI_EXEC_RULE_FORBID)
                               ? "forbid"
                               : (ev.needs_approval ? "prompt" : "allow");
    if (json_out) {
        csilk_json_t* out = csilk_json_object();
        csilk_json_add_string(out, "command", cmd_buf);
        csilk_json_add_string(out, "decision", decision);
        csilk_json_add_bool(out, "needs_approval", ev.needs_approval);
        csilk_json_add_string(out, "matched_rule", exec_rule_action_str_cli(ev.matched_rule));
        csilk_json_add_bool(out, "safe_readonly", ev.is_safe_readonly);
        csilk_json_add_bool(out, "dangerous", ev.is_dangerous);
        csilk_json_add_bool(out, "chained", ev.is_chained);
        csilk_json_add_string(out, "prefix_key", ev.prefix_key);
        csilk_json_add_string(out, "reason", ev.reason);
        csilk_json_add_string(out, "justification", ev.justification);
        char* s = csilk_json_serialize(out, NULL);
        csilk_json_free(out);
        if (s) {
            printf("%s\n", s);
            free(s);
        }
    } else {
        printf("decision:       %s\n", decision);
        printf("needs_approval: %s\n", ev.needs_approval ? "true" : "false");
        printf("matched_rule:   %s\n", exec_rule_action_str_cli(ev.matched_rule));
        printf("safe_readonly:  %s\n", ev.is_safe_readonly ? "true" : "false");
        printf("dangerous:      %s\n", ev.is_dangerous ? "true" : "false");
        printf("chained:        %s\n", ev.is_chained ? "true" : "false");
        if (ev.prefix_key[0]) {
            printf("prefix_key:     %s\n", ev.prefix_key);
        }
        if (ev.reason[0]) {
            printf("reason:         %s\n", ev.reason);
        }
        if (ev.justification[0]) {
            printf("justification:  %s\n", ev.justification);
        }
    }
    return 0;
}

int
pico_cli_run_features(int argc, char** argv)
{
    const char* sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "list";
    int         start = (argc > 0 && argv[0][0] != '-') ? 1 : 0;
    const char* cwd = ".";
    bool        workspace = false;
    bool        json_out = false;
    const char* feat_name = NULL;

    for (int i = start; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage:\n"
                   "  pico-agent features [list] [-C <dir>] [--json]\n"
                   "  pico-agent features enable <name> [--workspace -C <dir>]\n"
                   "  pico-agent features disable <name> [--workspace -C <dir>]\n"
                   "Features: web_search, hooks, mcp_pool, auto_compact, bell, thinking, subagents, memories\n");
            return 0;
        } else if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0) && i + 1 < argc) {
            cwd = argv[++i];
        } else if (strcmp(a, "--workspace") == 0) {
            workspace = true;
        } else if (strcmp(a, "--json") == 0) {
            json_out = true;
        } else if (!feat_name) {
            feat_name = a;
        } else {
            fprintf(stderr, "Error: unknown option '%s'\n", a);
            return 1;
        }
    }

    if (strcmp(sub, "enable") == 0 || strcmp(sub, "disable") == 0) {
        if (!feat_name || !feat_name[0]) {
            fprintf(stderr, "Error: feature name is required\n");
            return 1;
        }
        bool en = (strcmp(sub, "enable") == 0);
        char err_buf[256] = {0};
        if (pico_coding_config_set_feature(feat_name, en, workspace, cwd, err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to update feature");
            return 1;
        }
        printf("Feature '%s' %s (%s)\n", feat_name, en ? "enabled" : "disabled", workspace ? "workspace" : "user");
        return 0;
    }

    if (strcmp(sub, "list") != 0) {
        fprintf(stderr, "Error: unknown features subcommand '%s' (expected list|enable|disable)\n", sub);
        return 1;
    }

    pico_coding_config_t cfg;
    pico_coding_config_load(cwd, NULL, &cfg);
    bool f_ws = cfg.has_web_search ? cfg.web_search : false;
    bool f_hk = cfg.has_hooks_enabled ? cfg.hooks_enabled : true;
    bool f_mp = cfg.has_mcp_pool ? cfg.mcp_pool : true;
    bool f_ac = (cfg.auto_compact_pct >= 0);
    bool f_bl = cfg.has_bell ? cfg.bell : false;
    bool f_th = cfg.has_thinking ? cfg.enable_thinking : false;
    bool f_sa = cfg.has_subagents_enabled ? cfg.subagents_enabled : true;

    if (json_out) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_bool(o, "web_search", f_ws);
        csilk_json_add_bool(o, "hooks", f_hk);
        csilk_json_add_bool(o, "mcp_pool", f_mp);
        csilk_json_add_bool(o, "auto_compact", f_ac);
        csilk_json_add_bool(o, "bell", f_bl);
        csilk_json_add_bool(o, "thinking", f_th);
        csilk_json_add_bool(o, "subagents", f_sa);
        char* s = csilk_json_serialize(o, NULL);
        csilk_json_free(o);
        if (s) {
            printf("%s\n", s);
            free(s);
        }
    } else {
        printf("Features:\n");
        printf("  web_search    %s  (Enable web_search & fetch_webpage tools)\n", f_ws ? "on " : "off");
        printf("  hooks         %s  (Run PreToolUse/PostToolUse/Stop lifecycle hooks)\n", f_hk ? "on " : "off");
        printf("  mcp_pool      %s  (Reuse persistent stdio MCP subprocesses)\n", f_mp ? "on " : "off");
        printf("  auto_compact  %s  (Auto-compact history near context threshold)\n", f_ac ? "on " : "off");
        printf("  bell          %s  (Ring terminal bell on turn completion)\n", f_bl ? "on " : "off");
        printf("  thinking      %s  (Enable reasoning/thinking output by default)\n", f_th ? "on " : "off");
        printf("  subagents     %s  (Enable delegate_task & async subagent tools)\n", f_sa ? "on " : "off");
    }
    return 0;
}

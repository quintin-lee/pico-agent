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
coding_cli_config_cmd_unset(int argc, char** argv)
{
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

int
coding_cli_config_cmd_rules(int argc, char** argv)
{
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

int
coding_cli_config_cmd_set(int argc, char** argv)
{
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
    } else if (strcmp(key, "auto_continue") == 0) {
        csilk_json_add_bool(next, key, tmp.auto_continue);
    } else if (strcmp(key, "max_segments") == 0) {
        csilk_json_add_int(next, key, tmp.max_segments);
    } else if (strcmp(key, "task_timeout_sec") == 0) {
        csilk_json_add_int(next, key, tmp.task_timeout_sec);
    } else if (strcmp(key, "task_token_budget") == 0) {
        csilk_json_add_int(next, key, tmp.task_token_budget);
    } else if (strcmp(key, "task_cost_budget_usd") == 0) {
        csilk_json_add_number(next, key, tmp.task_cost_budget_usd);
    } else if (strcmp(key, "max_history_images") == 0) {
        /* Outbound image budget keys are size_t in the config struct; the
         * override parser already validated the range (0..1000000). Store as
         * JSON integers — the loader's numeric validation rejects strings, so
         * the previous generic string fallback silently dropped the value. */
        csilk_json_add_int(next, key, (int64_t)tmp.max_history_images);
    } else if (strcmp(key, "max_history_image_mb") == 0) {
        csilk_json_add_int(next, key, (int64_t)tmp.max_history_image_mb);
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

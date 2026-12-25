/* coding_config_override_ext.c — extended CLI key=value override handlers.
 * Split out of coding_config_override.c. */

#include "cli/config/coding_config_override_priv.h"
#include "cli/config/coding_config_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

int
coding_config_override_priv_apply_ext(pico_coding_config_t* cfg,
                                      const char*           key,
                                      const char*           val)
{
    if (strcmp(key, "sandbox_workspace_write.network_access") == 0 ||
        strcmp(key, "sandbox_network_access") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            cfg->has_sandbox_network = true;
            cfg->sandbox_network_access = true;
            cfg->origin_sandbox_network = PICO_CFG_ORIGIN_CLI;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->has_sandbox_network = true;
            cfg->sandbox_network_access = false;
            cfg->origin_sandbox_network = PICO_CFG_ORIGIN_CLI;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "sandbox_workspace_write.writable_roots") == 0) {
        if (!val[0]) {
            return -1;
        }
        pico_cfg_add_extra_dir_unique(cfg, val);
        return 0;
    }
    if (strcmp(key, "project_doc_max_bytes") == 0) {
        int v = atoi(val);
        if (v < 4096 || v > 131072) {
            return -1;
        }
        cfg->project_doc_max_bytes = v;
        return 0;
    }
    if (strcmp(key, "model_verbosity") == 0) {
        if (strcasecmp(val, "low") == 0) {
            snprintf(cfg->model_verbosity, sizeof(cfg->model_verbosity), "low");
            return 0;
        }
        if (strcasecmp(val, "medium") == 0) {
            snprintf(cfg->model_verbosity, sizeof(cfg->model_verbosity), "medium");
            return 0;
        }
        if (strcasecmp(val, "high") == 0) {
            snprintf(cfg->model_verbosity, sizeof(cfg->model_verbosity), "high");
            return 0;
        }
        if (strcasecmp(val, "default") == 0 || strcasecmp(val, "auto") == 0) {
            cfg->model_verbosity[0] = '\0';
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "hide_agent_reasoning") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            cfg->has_thinking = true;
            cfg->enable_thinking = false;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->has_thinking = true;
            cfg->enable_thinking = true;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "history.persistence") == 0 || strcmp(key, "history_persistence") == 0) {
        if (strcasecmp(val, "none") == 0) {
            cfg->history_disabled = true;
            return 0;
        }
        if (strcasecmp(val, "save-all") == 0 || strcasecmp(val, "save_all") == 0) {
            cfg->history_disabled = false;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "notify") == 0) {
        snprintf(cfg->notify_cmd, sizeof(cfg->notify_cmd), "%s", val);
        return 0;
    }
    if (strcmp(key, "env_policy") == 0 || strcmp(key, "shell_environment_policy") == 0) {
        if (strcasecmp(val, "core") != 0 && strcasecmp(val, "all") != 0 &&
            strcasecmp(val, "none") != 0 && strcasecmp(val, "minimal") != 0) {
            return -1;
        }
        cfg->has_env_policy = true;
        cfg->env_policy.mode = ai_env_policy_mode_from_string(val);
        return 0;
    }
    if (strcmp(key, "personality") == 0) {
        if (strcasecmp(val, "pragmatic") != 0 && strcasecmp(val, "friendly") != 0 &&
            strcasecmp(val, "terse") != 0) {
            return -1;
        }
        snprintf(cfg->personality, sizeof(cfg->personality), "%s", val);
        cfg->origin_personality = PICO_CFG_ORIGIN_CLI;
        return 0;
    }
    if (strcmp(key, "developer_instructions") == 0) {
        snprintf(cfg->developer_instructions, sizeof(cfg->developer_instructions), "%s", val);
        return 0;
    }
    if (strcmp(key, "model_instructions_file") == 0) {
        snprintf(cfg->model_instructions_file, sizeof(cfg->model_instructions_file), "%s", val);
        return 0;
    }
    if (strcmp(key, "subagents.max_concurrent") == 0) {
        int v = atoi(val);
        if (v < 1 || v > 8) {
            return -1;
        }
        cfg->subagent_max_concurrent = v;
        return 0;
    }
    if (strcmp(key, "subagents.max_depth") == 0) {
        int v = atoi(val);
        if (v < 1 || v > 3) {
            return -1;
        }
        cfg->subagent_max_depth = v;
        return 0;
    }
    if (strcmp(key, "subagents.default_max_turns") == 0) {
        int v = atoi(val);
        if (v < 1 || v > 30) {
            return -1;
        }
        cfg->subagent_default_max_turns = v;
        return 0;
    }
    if (strcmp(key, "agents.job_max_runtime_seconds") == 0 ||
        strcmp(key, "subagents.job_max_runtime_seconds") == 0) {
        int v = atoi(val);
        if (v < 10 || v > 3600) {
            return -1;
        }
        cfg->subagent_job_max_runtime_sec = v;
        return 0;
    }
    if (strcmp(key, "subagents.auto_mode") == 0) {
        if (strcasecmp(val, "off") == 0 || strcasecmp(val, "manual") == 0 ||
            strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0) {
            cfg->has_subagent_auto_mode = true;
            snprintf(cfg->subagent_auto_mode, sizeof(cfg->subagent_auto_mode), "off");
            return 0;
        }
        if (strcasecmp(val, "aggressive") == 0 || strcasecmp(val, "eager") == 0) {
            cfg->has_subagent_auto_mode = true;
            snprintf(cfg->subagent_auto_mode, sizeof(cfg->subagent_auto_mode), "aggressive");
            return 0;
        }
        if (strcasecmp(val, "auto") == 0 || strcasecmp(val, "balanced") == 0 ||
            strcasecmp(val, "on") == 0 || strcasecmp(val, "true") == 0 ||
            strcmp(val, "1") == 0) {
            cfg->has_subagent_auto_mode = true;
            snprintf(cfg->subagent_auto_mode, sizeof(cfg->subagent_auto_mode), "auto");
            return 0;
        }
        return -1;
    }
    if (strncmp(key, "features.", 9) == 0) {
        const char* fn = key + 9;
        bool        on = false;
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            on = true;
        } else if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 ||
                   strcasecmp(val, "off") == 0) {
            on = false;
        } else {
            return -1;
        }
        if (strcmp(fn, "web_search") == 0) {
            cfg->has_web_search = true;
            cfg->web_search = on;
            if (!on) {
                snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "disabled");
            } else if (!cfg->web_search_mode[0] ||
                       strcmp(cfg->web_search_mode, "disabled") == 0) {
                snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "live");
            }
            cfg->origin_web_search = PICO_CFG_ORIGIN_CLI;
            return 0;
        }
        if (strcmp(fn, "hooks") == 0) {
            cfg->has_hooks_enabled = true;
            cfg->hooks_enabled = on;
            return 0;
        }
        if (strcmp(fn, "mcp_pool") == 0) {
            cfg->has_mcp_pool = true;
            cfg->mcp_pool = on;
            return 0;
        }
        if (strcmp(fn, "mcp_lazy_startup") == 0) {
            cfg->has_mcp_lazy_startup = true;
            cfg->mcp_lazy_startup = on;
            return 0;
        }
        if (strcmp(fn, "subagents") == 0) {
            cfg->has_subagents_enabled = true;
            cfg->subagents_enabled = on;
            return 0;
        }
        if (strcmp(fn, "memories") == 0) {
            cfg->has_memories_enabled = true;
            cfg->memories_enabled = on;
            return 0;
        }
        if (strcmp(fn, "auto_compact") == 0) {
            cfg->auto_compact_pct = on ? 80 : -1;
            return 0;
        }
        if (strcmp(fn, "bell") == 0) {
            cfg->has_bell = true;
            cfg->bell = on;
            return 0;
        }
        if (strcmp(fn, "thinking") == 0) {
            cfg->has_thinking = true;
            cfg->enable_thinking = on;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "memories.max_bytes") == 0) {
        int mb = atoi(val);
        if (mb >= 512 && mb <= 32768) {
            cfg->memories_max_bytes = mb;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "otel.exporter") == 0) {
        snprintf(cfg->otel_exporter, sizeof(cfg->otel_exporter), "%s", val);
        return 0;
    }
    if (strcmp(key, "otel.endpoint") == 0) {
        snprintf(cfg->otel_endpoint, sizeof(cfg->otel_endpoint), "%s", val);
        return 0;
    }
    if (strcmp(key, "otel.log_user_prompt") == 0) {
        cfg->otel_log_user_prompt =
            (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0);
        return 0;
    }
    return -1;
}

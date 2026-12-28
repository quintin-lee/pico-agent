#include "cli/config/coding_config_override_priv.h"
#include "cli/config/coding_config_priv.h"
#include "cli/tui/coding_tui_theme.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

int
pico_coding_config_apply_override(pico_coding_config_t* cfg, const char* kv)
{
    if (!cfg || !kv || !kv[0]) {
        return -1;
    }
    const char* eq = strchr(kv, '=');
    if (!eq || eq == kv) {
        return -1;
    }
    size_t klen = (size_t)(eq - kv);
    if (klen >= 64) {
        return -1;
    }
    char key[64];
    memcpy(key, kv, klen);
    key[klen] = '\0';
    const char* val = eq + 1;

    if (strcmp(key, "model") == 0) {
        snprintf(cfg->model, sizeof(cfg->model), "%s", val);
        cfg->origin_model = PICO_CFG_ORIGIN_CLI;
        return 0;
    }
    if (strcmp(key, "provider") == 0) {
        snprintf(cfg->provider, sizeof(cfg->provider), "%s", val);
        cfg->origin_provider = PICO_CFG_ORIGIN_CLI;
        return 0;
    }
    if (strcmp(key, "reasoning_effort") == 0 || strcmp(key, "effort") == 0) {
        if (strcasecmp(val, "auto") != 0 && strcasecmp(val, "minimal") != 0 &&
            strcasecmp(val, "low") != 0 && strcasecmp(val, "medium") != 0 &&
            strcasecmp(val, "high") != 0 && strcasecmp(val, "xhigh") != 0) {
            return -1;
        }
        snprintf(cfg->reasoning_effort, sizeof(cfg->reasoning_effort), "%s", val);
        cfg->origin_reasoning_effort = PICO_CFG_ORIGIN_CLI;
        return 0;
    }
    if (strcmp(key, "service_tier") == 0) {
        if (strcasecmp(val, "auto") == 0 || strcasecmp(val, "default") == 0 ||
            strcasecmp(val, "off") == 0) {
            cfg->service_tier[0] = '\0';
        } else if (strcasecmp(val, "fast") == 0 || strcasecmp(val, "on") == 0) {
            snprintf(cfg->service_tier, sizeof(cfg->service_tier), "fast");
        } else if (strcasecmp(val, "priority") == 0) {
            snprintf(cfg->service_tier, sizeof(cfg->service_tier), "priority");
        } else if (strcasecmp(val, "flex") == 0) {
            snprintf(cfg->service_tier, sizeof(cfg->service_tier), "flex");
        } else {
            return -1;
        }
        cfg->origin_service_tier = PICO_CFG_ORIGIN_CLI;
        return 0;
    }
    if (strcmp(key, "fast_mode") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            snprintf(cfg->service_tier, sizeof(cfg->service_tier), "fast");
            cfg->origin_service_tier = PICO_CFG_ORIGIN_CLI;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->service_tier[0] = '\0';
            cfg->origin_service_tier = PICO_CFG_ORIGIN_CLI;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "model_reasoning_summary") == 0 || strcmp(key, "reasoning_summary") == 0) {
        if (strcasecmp(val, "auto") == 0 || strcasecmp(val, "concise") == 0 ||
            strcasecmp(val, "detailed") == 0 || strcasecmp(val, "none") == 0) {
            snprintf(cfg->model_reasoning_summary, sizeof(cfg->model_reasoning_summary), "%s", val);
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "sandbox") == 0 || strcmp(key, "sandbox_mode") == 0) {
        cfg->has_sandbox = true;
        cfg->sandbox = ai_sandbox_mode_from_string(val);
        cfg->origin_sandbox = PICO_CFG_ORIGIN_CLI;
        return 0;
    }
    if (strcmp(key, "approval") == 0 || strcmp(key, "approval_policy") == 0) {
        cfg->has_approval = true;
        cfg->approval = ai_approval_policy_from_string(val);
        cfg->origin_approval = PICO_CFG_ORIGIN_CLI;
        return 0;
    }
    if (strcmp(key, "max_turns") == 0) {
        int v = atoi(val);
        if (v <= 0 || v > AI_CODING_MAX_TURNS_LIMIT) {
            return -1;
        }
        cfg->max_turns = v;
        cfg->origin_max_turns = PICO_CFG_ORIGIN_CLI;
        return 0;
    }
    if (strcmp(key, "auto_continue") == 0) {
        bool bv = false;
        if (!pico_cfg_parse_auto_continue_str(val, &bv)) {
            return -1;
        }
        cfg->auto_continue = bv;
        return 0;
    }
    if (strcmp(key, "max_segments") == 0) {
        int v = 0;
        if (!pico_cfg_parse_max_segments_str(val, &v)) {
            return -1;
        }
        cfg->max_segments = v;
        return 0;
    }
    if (strcmp(key, "task_timeout_sec") == 0) {
        int v = 0;
        if (!pico_cfg_parse_task_timeout_sec_str(val, &v)) {
            return -1;
        }
        cfg->task_timeout_sec = v;
        return 0;
    }
    if (strcmp(key, "task_token_budget") == 0) {
        int v = 0;
        if (!pico_cfg_parse_task_token_budget_str(val, &v)) {
            return -1;
        }
        cfg->task_token_budget = v;
        return 0;
    }
    if (strcmp(key, "max_history_images") == 0) {
        size_t v = 0;
        if (!pico_cfg_parse_image_budget_str(val, &v)) {
            return -1;
        }
        cfg->max_history_images = v;
        return 0;
    }
    if (strcmp(key, "max_history_image_mb") == 0) {
        size_t v = 0;
        if (!pico_cfg_parse_image_budget_str(val, &v)) {
            return -1;
        }
        cfg->max_history_image_mb = v;
        return 0;
    }
    if (strcmp(key, "task_cost_budget_usd") == 0) {
        double dv = 0.0;
        if (!pico_cfg_parse_task_cost_budget_usd_str(val, &dv)) {
            return -1;
        }
        cfg->task_cost_budget_usd = dv;
        return 0;
    }
    if (strcmp(key, "context_window") == 0) {
        int v = atoi(val);
        if (v < 4096) {
            return -1;
        }
        cfg->context_window = v;
        return 0;
    }
    if (strcmp(key, "thinking") == 0 || strcmp(key, "enable_thinking") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            cfg->has_thinking = true;
            cfg->enable_thinking = true;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->has_thinking = true;
            cfg->enable_thinking = false;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "add_dir") == 0) {
        if (!val[0]) {
            return -1;
        }
        pico_cfg_add_extra_dir_unique(cfg, val);
        return 0;
    }
    if (strcmp(key, "web_search") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0 ||
            strcasecmp(val, "live") == 0) {
            cfg->has_web_search = true;
            cfg->web_search = true;
            if (strcasecmp(val, "live") == 0 || !cfg->web_search_mode[0] ||
                strcmp(cfg->web_search_mode, "disabled") == 0) {
                snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "live");
            }
            cfg->origin_web_search = PICO_CFG_ORIGIN_CLI;
            return 0;
        }
        if (strcasecmp(val, "cached") == 0) {
            cfg->has_web_search = true;
            cfg->web_search = true;
            snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "cached");
            cfg->origin_web_search = PICO_CFG_ORIGIN_CLI;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0 ||
            strcasecmp(val, "disabled") == 0) {
            cfg->has_web_search = true;
            cfg->web_search = false;
            snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "disabled");
            cfg->origin_web_search = PICO_CFG_ORIGIN_CLI;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "auto_compact_pct") == 0) {
        int v = atoi(val);
        if (v == 0) {
            cfg->auto_compact_pct = -1;
            return 0;
        }
        if (v < 40 || v > 95) {
            return -1;
        }
        cfg->auto_compact_pct = v;
        return 0;
    }
    if (strcmp(key, "bell") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            cfg->has_bell = true;
            cfg->bell = true;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->has_bell = true;
            cfg->bell = false;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "tui_mouse_scroll") == 0 || strcmp(key, "tui.mouse_scroll") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            cfg->tui_mouse_scroll = true;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->tui_mouse_scroll = false;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "tui.alt_screen") == 0 || strcmp(key, "tui_alt_screen") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            cfg->has_tui_alt_screen = true;
            cfg->tui_alt_screen = true;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->has_tui_alt_screen = true;
            cfg->tui_alt_screen = false;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "tui.theme") == 0 || strcmp(key, "tui_theme") == 0) {
        const char* norm = tui_theme_normalize(val);
        if (norm) {
            snprintf(cfg->tui_theme, sizeof(cfg->tui_theme), "%s", norm);
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "web_search_mode") == 0) {
        if (strcasecmp(val, "live") == 0 || strcasecmp(val, "cached") == 0) {
            cfg->has_web_search = true;
            cfg->web_search = true;
            snprintf(cfg->web_search_mode,
                     sizeof(cfg->web_search_mode),
                     "%s",
                     strcasecmp(val, "cached") == 0 ? "cached" : "live");
            cfg->origin_web_search = PICO_CFG_ORIGIN_CLI;
            return 0;
        }
        if (strcasecmp(val, "disabled") == 0 || strcasecmp(val, "off") == 0) {
            cfg->has_web_search = true;
            cfg->web_search = false;
            snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "disabled");
            cfg->origin_web_search = PICO_CFG_ORIGIN_CLI;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "agents.max_threads") == 0 || strcmp(key, "agents.max_concurrent") == 0) {
        int v = atoi(val);
        if (v < 1 || v > 8) {
            return -1;
        }
        cfg->subagent_max_concurrent = v;
        return 0;
    }
    if (strcmp(key, "agents.max_depth") == 0) {
        int v = atoi(val);
        if (v < 1 || v > 3) {
            return -1;
        }
        cfg->subagent_max_depth = v;
        return 0;
    }
    return coding_config_override_priv_apply_ext(cfg, key, val);
}

/* coding_config_layer.c — strict layer validation + JSON layer application.
 * Split out of coding_config.c (single-layer application FSM). */

#include "cli/config/coding_config_layer_priv.h"
#include "cli/config/coding_config_priv.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

/* -------------------------------------------------------------------------- */
/* Strict layer validation                                                    */
/* -------------------------------------------------------------------------- */

bool
pico_cfg_is_known_config_key(const char* k)
{
    static const char* const k_allowed[] = {
        "provider", "model_provider", "model", "reasoning_effort", "model_reasoning_effort",
        "effort", "service_tier", "fast_mode", "model_reasoning_summary", "reasoning_summary",
        "sandbox_mode", "sandbox", "approval_policy", "approval", "max_turns",
        "auto_continue", "max_segments", "task_timeout_sec", "task_token_budget", "task_cost_budget_usd",
        "max_history_images", "max_history_image_mb",
        "context_window", "model_context_window", "thinking", "enable_thinking",
        "hide_agent_reasoning", "web_search", "web_search_mode", "auto_compact_pct",
        "bell", "tui", "tui_mouse_scroll", "tui_alt_screen", "tui_theme",
        "sandbox_network_access", "sandbox_workspace_write", "project_doc_max_bytes",
        "project_doc_fallback_filenames", "model_verbosity", "history",
        "history_persistence", "notify", "shell_environment_policy", "env_policy",
        "personality", "developer_instructions", "model_instructions_file",
        "hooks", "features", "subagents", "agents", "memories", "otel", "lsp",
        "profile", "projects", "profiles", "mcp_servers", "mcpServers",
        "add_dirs", "writable_roots", "exec_policy", NULL
    };
    if (!k) {
        return false;
    }
    for (int i = 0; k_allowed[i]; i++) {
        if (strcmp(k, k_allowed[i]) == 0) {
            return true;
        }
    }
    return false;
}

int
pico_cfg_validate_config_layer_strict(const csilk_json_t* obj,
                             const char*         src_path,
                             char*               err_buf,
                             size_t              err_cap)
{
    if (!obj || !csilk_json_is_object(obj)) {
        return 0;
    }
    size_t n = csilk_json_object_size(obj);
    for (size_t i = 0; i < n; i++) {
        const char* k = csilk_json_object_key(obj, i);
        if (!pico_cfg_is_known_config_key(k)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf,
                         err_cap,
                         "unknown config key '%s' in %s",
                         k ? k : "",
                         src_path ? src_path : "<config>");
            }
            return -1;
        }
    }
    const char* sb = csilk_json_get_string(obj, "sandbox_mode");
    if (!sb || !sb[0]) sb = csilk_json_get_string(obj, "sandbox");
    if (sb && sb[0] &&
        strcasecmp(sb, "read-only") != 0 && strcasecmp(sb, "workspace-write") != 0 &&
        strcasecmp(sb, "danger-full-access") != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid sandbox_mode '%s' in %s", sb, src_path ? src_path : "<config>");
        }
        return -1;
    }
    const char* ap = csilk_json_get_string(obj, "approval_policy");
    if (!ap || !ap[0]) ap = csilk_json_get_string(obj, "approval");
    if (ap && ap[0] &&
        strcasecmp(ap, "on-request") != 0 && strcasecmp(ap, "on-failure") != 0 &&
        strcasecmp(ap, "never") != 0 && strcasecmp(ap, "untrusted") != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid approval_policy '%s' in %s", ap, src_path ? src_path : "<config>");
        }
        return -1;
    }
    const csilk_json_t* mt = csilk_json_get(obj, "max_turns");
    if (mt && (!csilk_json_is_number(mt) || csilk_json_as_int64(mt, 0) <= 0 ||
               csilk_json_as_int64(mt, 0) > AI_CODING_MAX_TURNS_LIMIT)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid max_turns in %s", src_path ? src_path : "<config>");
        }
        return -1;
    }
    const csilk_json_t* ac = csilk_json_get(obj, "auto_continue");
    if (ac && !pico_cfg_validate_auto_continue_json(ac)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid auto_continue (expected boolean) in %s", src_path ? src_path : "<config>");
        }
        return -1;
    }
    const csilk_json_t* ms = csilk_json_get(obj, "max_segments");
    if (ms && !pico_cfg_validate_max_segments_json(ms)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid max_segments (expected integer 1..%d) in %s", AI_CODING_MAX_SEGMENTS_LIMIT, src_path ? src_path : "<config>");
        }
        return -1;
    }
    const csilk_json_t* tto = csilk_json_get(obj, "task_timeout_sec");
    if (tto && !pico_cfg_validate_task_timeout_sec_json(tto)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid task_timeout_sec (expected integer 0..604800) in %s", src_path ? src_path : "<config>");
        }
        return -1;
    }
    const csilk_json_t* ttb = csilk_json_get(obj, "task_token_budget");
    if (ttb && !pico_cfg_validate_task_token_budget_json(ttb)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid task_token_budget (expected non-negative integer) in %s", src_path ? src_path : "<config>");
        }
        return -1;
    }
    const csilk_json_t* mhi = csilk_json_get(obj, "max_history_images");
    if (mhi && !pico_cfg_validate_task_token_budget_json(mhi)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid max_history_images (expected non-negative integer) in %s", src_path ? src_path : "<config>");
        }
        return -1;
    }
    const csilk_json_t* mhimb = csilk_json_get(obj, "max_history_image_mb");
    if (mhimb && !pico_cfg_validate_task_token_budget_json(mhimb)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid max_history_image_mb (expected non-negative integer) in %s", src_path ? src_path : "<config>");
        }
        return -1;
    }
    const csilk_json_t* tcb = csilk_json_get(obj, "task_cost_budget_usd");
    if (tcb && !pico_cfg_validate_task_cost_budget_usd_json(tcb)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid task_cost_budget_usd (expected finite number >= 0) in %s", src_path ? src_path : "<config>");
        }
        return -1;
    }
    const char* re = csilk_json_get_string(obj, "reasoning_effort");
    if (!re || !re[0]) re = csilk_json_get_string(obj, "model_reasoning_effort");
    if (!re || !re[0]) re = csilk_json_get_string(obj, "effort");
    if (re && re[0] &&
        strcasecmp(re, "auto") != 0 && strcasecmp(re, "minimal") != 0 &&
        strcasecmp(re, "low") != 0 && strcasecmp(re, "medium") != 0 &&
        strcasecmp(re, "high") != 0 && strcasecmp(re, "xhigh") != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid reasoning_effort '%s' in %s", re, src_path ? src_path : "<config>");
        }
        return -1;
    }
    const char* stier = csilk_json_get_string(obj, "service_tier");
    if (stier && stier[0] &&
        strcasecmp(stier, "auto") != 0 && strcasecmp(stier, "default") != 0 &&
        strcasecmp(stier, "fast") != 0 && strcasecmp(stier, "priority") != 0 &&
        strcasecmp(stier, "flex") != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid service_tier '%s' in %s", stier, src_path ? src_path : "<config>");
        }
        return -1;
    }
    const char* rsum = csilk_json_get_string(obj, "model_reasoning_summary");
    if (!rsum || !rsum[0]) rsum = csilk_json_get_string(obj, "reasoning_summary");
    if (rsum && rsum[0] &&
        strcasecmp(rsum, "auto") != 0 && strcasecmp(rsum, "concise") != 0 &&
        strcasecmp(rsum, "detailed") != 0 && strcasecmp(rsum, "none") != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid model_reasoning_summary '%s' in %s", rsum, src_path ? src_path : "<config>");
        }
        return -1;
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Layer recording + application                                                */
/* -------------------------------------------------------------------------- */

void
pico_cfg_record_active_layer(pico_coding_config_t* cfg, const char* type, const char* path)
{
    if (!cfg || !path || !path[0]) {
        return;
    }
    for (size_t i = 0; i < cfg->active_layer_count; i++) {
        if (strcmp(cfg->active_layer_paths[i], path) == 0) {
            return;
        }
    }
    if (cfg->active_layer_count < AI_MAX_CFG_LAYERS) {
        size_t idx = cfg->active_layer_count++;
        snprintf(cfg->active_layer_types[idx],
                 sizeof(cfg->active_layer_types[idx]),
                 "%s",
                 type ? type : "user");
        snprintf(cfg->active_layer_paths[idx],
                 sizeof(cfg->active_layer_paths[idx]),
                 "%s",
                 path);
    }
}

void
pico_cfg_apply_json_layer(const csilk_json_t*   obj,
                          pico_coding_config_t* cfg,
                          bool                  restricted,
                          bool                  ignore_rules,
                          pico_cfg_origin_t     origin)
{
    if (!obj || !csilk_json_is_object(obj) || !cfg) {
        return;
    }
    coding_config_layer_priv_apply_fields(obj, cfg, restricted, origin);
    coding_config_layer_priv_apply_sections(obj, cfg, restricted, ignore_rules, origin);
    pico_cfg_apply_extra_layer(obj, cfg, restricted);
}

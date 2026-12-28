/* coding_config_layer_fields.c — scalar/TUI/sandbox/history/notify layer fields.
 * Split out of coding_config_layer.c. */

#include "cli/config/coding_config_layer_priv.h"
#include "cli/config/coding_config_priv.h"
#include "cli/tui/coding_tui_theme.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

void
coding_config_layer_priv_apply_fields(const csilk_json_t*   obj,
                                      pico_coding_config_t* cfg,
                                      bool                  restricted,
                                      pico_cfg_origin_t     origin)
{
    const char* s = csilk_json_get_string(obj, "provider");
    if (!s || !s[0]) {
        s = csilk_json_get_string(obj, "model_provider");
    }
    if (s && s[0]) {
        snprintf(cfg->provider, sizeof(cfg->provider), "%s", s);
        cfg->origin_provider = origin;
    }
    s = csilk_json_get_string(obj, "model");
    if (s && s[0]) {
        snprintf(cfg->model, sizeof(cfg->model), "%s", s);
        cfg->origin_model = origin;
    }
    s = csilk_json_get_string(obj, "reasoning_effort");
    if (!s || !s[0]) {
        s = csilk_json_get_string(obj, "model_reasoning_effort");
    }
    if (!s || !s[0]) {
        s = csilk_json_get_string(obj, "effort");
    }
    if (s && s[0]) {
        snprintf(cfg->reasoning_effort, sizeof(cfg->reasoning_effort), "%s", s);
        cfg->origin_reasoning_effort = origin;
    }
    s = csilk_json_get_string(obj, "service_tier");
    if (s && s[0]) {
        if (strcasecmp(s, "auto") == 0 || strcasecmp(s, "default") == 0) {
            cfg->service_tier[0] = '\0';
        } else if (strcasecmp(s, "fast") == 0) {
            snprintf(cfg->service_tier, sizeof(cfg->service_tier), "fast");
        } else if (strcasecmp(s, "priority") == 0) {
            snprintf(cfg->service_tier, sizeof(cfg->service_tier), "priority");
        } else if (strcasecmp(s, "flex") == 0) {
            snprintf(cfg->service_tier, sizeof(cfg->service_tier), "flex");
        }
        cfg->origin_service_tier = origin;
    }
    const csilk_json_t* fm = csilk_json_get(obj, "fast_mode");
    if (fm && csilk_json_is_bool(fm)) {
        if (csilk_json_bool_value(fm)) {
            snprintf(cfg->service_tier, sizeof(cfg->service_tier), "fast");
        } else {
            cfg->service_tier[0] = '\0';
        }
        cfg->origin_service_tier = origin;
    }
    s = csilk_json_get_string(obj, "model_reasoning_summary");
    if (!s || !s[0]) {
        s = csilk_json_get_string(obj, "reasoning_summary");
    }
    if (s && s[0]) {
        if (strcasecmp(s, "auto") == 0) {
            snprintf(cfg->model_reasoning_summary, sizeof(cfg->model_reasoning_summary), "auto");
        } else if (strcasecmp(s, "concise") == 0) {
            snprintf(cfg->model_reasoning_summary, sizeof(cfg->model_reasoning_summary), "concise");
        } else if (strcasecmp(s, "detailed") == 0) {
            snprintf(cfg->model_reasoning_summary, sizeof(cfg->model_reasoning_summary), "detailed");
        } else if (strcasecmp(s, "none") == 0) {
            snprintf(cfg->model_reasoning_summary, sizeof(cfg->model_reasoning_summary), "none");
        }
    }
    s = csilk_json_get_string(obj, "sandbox_mode");
    if (!s || !s[0]) {
        s = csilk_json_get_string(obj, "sandbox");
    }
    if (s && s[0]) {
        ai_sandbox_mode_t next_sb = ai_sandbox_mode_from_string(s);
        ai_sandbox_mode_t cur_sb = cfg->has_sandbox ? cfg->sandbox : AI_SANDBOX_READ_ONLY;
        if (restricted && next_sb > cur_sb) {
            cfg->workspace_trust_restricted = true;
        } else {
            cfg->has_sandbox = true;
            cfg->sandbox = next_sb;
            cfg->origin_sandbox = origin;
        }
    }
    s = csilk_json_get_string(obj, "approval_policy");
    if (!s || !s[0]) {
        s = csilk_json_get_string(obj, "approval");
    }
    if (s && s[0]) {
        ai_approval_policy_t next_ap = ai_approval_policy_from_string(s);
        ai_approval_policy_t cur_ap = cfg->has_approval ? cfg->approval : AI_APPROVAL_ON_REQUEST;
        if (restricted && (next_ap >= AI_APPROVAL_ON_FAILURE || next_ap > cur_ap)) {
            cfg->workspace_trust_restricted = true;
        } else {
            cfg->has_approval = true;
            cfg->approval = next_ap;
            cfg->origin_approval = origin;
        }
    }
    const csilk_json_t* mt = csilk_json_get(obj, "max_turns");
    if (mt && csilk_json_is_number(mt)) {
        int v = (int)csilk_json_as_int64(mt, 0);
        if (v > 0 && v <= AI_CODING_MAX_TURNS_LIMIT) {
            cfg->max_turns = v;
            cfg->origin_max_turns = origin;
        }
    }
    const csilk_json_t* ac = csilk_json_get(obj, "auto_continue");
    if (ac && pico_cfg_validate_auto_continue_json(ac)) {
        cfg->auto_continue = csilk_json_bool_value(ac);
    }
    const csilk_json_t* ms = csilk_json_get(obj, "max_segments");
    if (ms && pico_cfg_validate_max_segments_json(ms)) {
        cfg->max_segments = (int)csilk_json_number_value(ms);
    }
    const csilk_json_t* tto = csilk_json_get(obj, "task_timeout_sec");
    if (tto && pico_cfg_validate_task_timeout_sec_json(tto)) {
        cfg->task_timeout_sec = (int)csilk_json_number_value(tto);
    }
    const csilk_json_t* ttb = csilk_json_get(obj, "task_token_budget");
    if (ttb && pico_cfg_validate_task_token_budget_json(ttb)) {
        cfg->task_token_budget = (int)csilk_json_number_value(ttb);
    }
    const csilk_json_t* mhi = csilk_json_get(obj, "max_history_images");
    if (mhi && pico_cfg_validate_task_token_budget_json(mhi)) {
        cfg->max_history_images = (size_t)csilk_json_number_value(mhi);
    }
    const csilk_json_t* mhimb = csilk_json_get(obj, "max_history_image_mb");
    if (mhimb && pico_cfg_validate_task_token_budget_json(mhimb)) {
        cfg->max_history_image_mb = (size_t)csilk_json_number_value(mhimb);
    }
    const csilk_json_t* tcb = csilk_json_get(obj, "task_cost_budget_usd");
    if (tcb && pico_cfg_validate_task_cost_budget_usd_json(tcb)) {
        cfg->task_cost_budget_usd = csilk_json_number_value(tcb);
    }
    const csilk_json_t* cw = csilk_json_get(obj, "context_window");
    if (cw && csilk_json_is_number(cw)) {
        int v = (int)csilk_json_as_int64(cw, 0);
        if (v >= 4096) {
            cfg->context_window = v;
        }
    }
    const csilk_json_t* th = csilk_json_get(obj, "enable_thinking");
    if (!th) {
        th = csilk_json_get(obj, "thinking");
    }
    if (th && csilk_json_is_bool(th)) {
        cfg->has_thinking = true;
        cfg->enable_thinking = csilk_json_bool_value(th);
    }
    const csilk_json_t* ws = csilk_json_get(obj, "web_search");
    if (ws) {
        if (csilk_json_is_bool(ws)) {
            cfg->has_web_search = true;
            cfg->web_search = csilk_json_bool_value(ws);
            snprintf(cfg->web_search_mode,
                     sizeof(cfg->web_search_mode),
                     "%s",
                     cfg->web_search ? "live" : "disabled");
            cfg->origin_web_search = origin;
        } else if (csilk_json_is_string(ws)) {
            const char* wms = csilk_json_string_value(ws);
            if (wms && (strcasecmp(wms, "live") == 0 || strcasecmp(wms, "cached") == 0)) {
                cfg->has_web_search = true;
                cfg->web_search = true;
                snprintf(cfg->web_search_mode,
                         sizeof(cfg->web_search_mode),
                         "%s",
                         strcasecmp(wms, "cached") == 0 ? "cached" : "live");
                cfg->origin_web_search = origin;
            } else if (wms && (strcasecmp(wms, "disabled") == 0 || strcasecmp(wms, "off") == 0 ||
                               strcasecmp(wms, "false") == 0)) {
                cfg->has_web_search = true;
                cfg->web_search = false;
                snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "disabled");
                cfg->origin_web_search = origin;
            }
        }
    }
    const csilk_json_t* tui_obj = csilk_json_get_object(obj, "tui");
    if (tui_obj && csilk_json_is_object(tui_obj)) {
        const csilk_json_t* tv = csilk_json_get(tui_obj, "mouse_scroll");
        if (tv && csilk_json_is_bool(tv)) {
            cfg->tui_mouse_scroll = csilk_json_bool_value(tv);
        }
        const csilk_json_t* tas = csilk_json_get(tui_obj, "alt_screen");
        if (tas && csilk_json_is_bool(tas)) {
            cfg->has_tui_alt_screen = true;
            cfg->tui_alt_screen = csilk_json_bool_value(tas);
        }
        tv = csilk_json_get(tui_obj, "bell");
        if (!tv) {
            tv = csilk_json_get(tui_obj, "notifications");
        }
        if (tv && csilk_json_is_bool(tv)) {
            cfg->has_bell = true;
            cfg->bell = csilk_json_bool_value(tv);
        }
        const char* thm = csilk_json_get_string(tui_obj, "theme");
        if (thm) {
            const char* norm = tui_theme_normalize(thm);
            if (norm) {
                snprintf(cfg->tui_theme, sizeof(cfg->tui_theme), "%s", norm);
            }
        }
    }
    const csilk_json_t* acp = csilk_json_get(obj, "auto_compact_pct");
    if (acp && csilk_json_is_number(acp)) {
        int v = (int)csilk_json_as_int64(acp, 0);
        if (v == 0) {
            cfg->auto_compact_pct = -1;
        } else if (v >= 40 && v <= 95) {
            cfg->auto_compact_pct = v;
        }
    }
    const csilk_json_t* bell_n = csilk_json_get(obj, "bell");
    if (bell_n && csilk_json_is_bool(bell_n)) {
        cfg->has_bell = true;
        cfg->bell = csilk_json_bool_value(bell_n);
    }
    const csilk_json_t* tms = csilk_json_get(obj, "tui_mouse_scroll");
    if (tms && csilk_json_is_bool(tms)) {
        cfg->tui_mouse_scroll = csilk_json_bool_value(tms);
    }
    const csilk_json_t* tas_top = csilk_json_get(obj, "tui_alt_screen");
    if (tas_top && csilk_json_is_bool(tas_top)) {
        cfg->has_tui_alt_screen = true;
        cfg->tui_alt_screen = csilk_json_bool_value(tas_top);
    }
    const char* thm_top = csilk_json_get_string(obj, "tui_theme");
    if (thm_top) {
        const char* norm = tui_theme_normalize(thm_top);
        if (norm) {
            snprintf(cfg->tui_theme, sizeof(cfg->tui_theme), "%s", norm);
        }
    }
    const csilk_json_t* har = csilk_json_get(obj, "hide_agent_reasoning");
    if (har && csilk_json_is_bool(har)) {
        cfg->has_thinking = true;
        cfg->enable_thinking = !csilk_json_bool_value(har);
    }
    s = csilk_json_get_string(obj, "model_verbosity");
    if (s && s[0]) {
        if (strcasecmp(s, "low") == 0) {
            snprintf(cfg->model_verbosity, sizeof(cfg->model_verbosity), "low");
        } else if (strcasecmp(s, "medium") == 0) {
            snprintf(cfg->model_verbosity, sizeof(cfg->model_verbosity), "medium");
        } else if (strcasecmp(s, "high") == 0) {
            snprintf(cfg->model_verbosity, sizeof(cfg->model_verbosity), "high");
        }
    }
    const csilk_json_t* pdmb = csilk_json_get(obj, "project_doc_max_bytes");
    if (pdmb && csilk_json_is_number(pdmb)) {
        int v = (int)csilk_json_as_int64(pdmb, 0);
        if (v >= 4096 && v <= 131072) {
            cfg->project_doc_max_bytes = v;
        }
    }
    const csilk_json_t* pdfb = csilk_json_get_array(obj, "project_doc_fallback_filenames");
    if (pdfb && csilk_json_is_array(pdfb)) {
        size_t n = csilk_json_array_size(pdfb);
        for (size_t i = 0; i < n && cfg->project_doc_fallback_count < AI_MAX_DOC_FALLBACK_NAMES; i++) {
            const char* fn = csilk_json_string_value(csilk_json_array_get(pdfb, i));
            if (!fn || !fn[0] || strlen(fn) >= 64 || strchr(fn, '/') != NULL ||
                strstr(fn, "..") != NULL) {
                continue;
            }
            bool exists = false;
            for (size_t j = 0; j < cfg->project_doc_fallback_count; j++) {
                if (strcmp(cfg->project_doc_fallback_filenames[j], fn) == 0) {
                    exists = true;
                    break;
                }
            }
            if (!exists) {
                snprintf(cfg->project_doc_fallback_filenames[cfg->project_doc_fallback_count++],
                         64,
                         "%s",
                         fn);
            }
        }
    }
    const csilk_json_t* sna_top = csilk_json_get(obj, "sandbox_network_access");
    if (sna_top && csilk_json_is_bool(sna_top)) {
        bool bv = csilk_json_bool_value(sna_top);
        if (restricted && bv) {
            cfg->workspace_trust_restricted = true;
        } else {
            cfg->has_sandbox_network = true;
            cfg->sandbox_network_access = bv;
            cfg->origin_sandbox_network = origin;
        }
    }
    const csilk_json_t* sww = csilk_json_get_object(obj, "sandbox_workspace_write");
    if (sww && csilk_json_is_object(sww)) {
        const csilk_json_t* wr = csilk_json_get_array(sww, "writable_roots");
        if (wr && csilk_json_is_array(wr)) {
            if (restricted) {
                if (csilk_json_array_size(wr) > 0) {
                    cfg->workspace_trust_restricted = true;
                }
            } else {
                size_t n = csilk_json_array_size(wr);
                for (size_t i = 0; i < n; i++) {
                    const char* ds = csilk_json_string_value(csilk_json_array_get(wr, i));
                    if (ds && ds[0]) {
                        pico_cfg_add_extra_dir_unique(cfg, ds);
                    }
                }
            }
        }
        const csilk_json_t* na = csilk_json_get(sww, "network_access");
        if (na && csilk_json_is_bool(na)) {
            bool bv = csilk_json_bool_value(na);
            if (restricted && bv) {
                cfg->workspace_trust_restricted = true;
            } else {
                cfg->has_sandbox_network = true;
                cfg->sandbox_network_access = bv;
                cfg->origin_sandbox_network = origin;
            }
        }
    }
    const csilk_json_t* hist_obj = csilk_json_get_object(obj, "history");
    const char*         hist_pers = hist_obj ? csilk_json_get_string(hist_obj, "persistence") : NULL;
    if (!hist_pers || !hist_pers[0]) {
        hist_pers = csilk_json_get_string(obj, "history_persistence");
    }
    if (hist_pers && hist_pers[0]) {
        if (strcasecmp(hist_pers, "none") == 0) {
            cfg->history_disabled = true;
        } else if (strcasecmp(hist_pers, "save-all") == 0 ||
                   strcasecmp(hist_pers, "save_all") == 0) {
            cfg->history_disabled = false;
        }
    }
    const csilk_json_t* notify_n = csilk_json_get(obj, "notify");
    if (notify_n && restricted) {
        cfg->workspace_trust_restricted = true;
    } else if (notify_n) {
        if (csilk_json_is_string(notify_n)) {
            const char* ns = csilk_json_string_value(notify_n);
            if (ns) {
                snprintf(cfg->notify_cmd, sizeof(cfg->notify_cmd), "%s", ns);
            }
        } else if (csilk_json_is_array(notify_n)) {
            size_t n = csilk_json_array_size(notify_n);
            size_t pos = 0;
            cfg->notify_cmd[0] = '\0';
            for (size_t i = 0; i < n && pos + 4 < sizeof(cfg->notify_cmd); i++) {
                const csilk_json_t* it = csilk_json_array_get(notify_n, i);
                const char*         part = csilk_json_string_value(it);
                if (!part) {
                    continue;
                }
                if (pos > 0) {
                    cfg->notify_cmd[pos++] = ' ';
                }
                if (pos + 2 >= sizeof(cfg->notify_cmd)) {
                    break;
                }
                cfg->notify_cmd[pos++] = '\'';
                for (const char* p = part; *p && pos + 5 < sizeof(cfg->notify_cmd); p++) {
                    if (*p == '\'') {
                        memcpy(cfg->notify_cmd + pos, "'\\''", 4);
                        pos += 4;
                    } else {
                        cfg->notify_cmd[pos++] = *p;
                    }
                }
                cfg->notify_cmd[pos++] = '\'';
                cfg->notify_cmd[pos] = '\0';
            }
        }
    }
}

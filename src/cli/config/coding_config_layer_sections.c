/* coding_config_layer_sections.c — env_policy, instructions, hooks, features,
 * subagents, add_dirs, exec_policy, and lsp layer sections.
 * Split out of coding_config_layer.c. */

#include "cli/config/coding_config_layer_priv.h"
#include "cli/config/coding_config_priv.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

void
coding_config_layer_priv_apply_sections(const csilk_json_t*   obj,
                                        pico_coding_config_t* cfg,
                                        bool                  restricted,
                                        bool                  ignore_rules,
                                        pico_cfg_origin_t     origin)
{
    const csilk_json_t* envp = csilk_json_get_object(obj, "shell_environment_policy");
    if (envp && csilk_json_is_object(envp)) {
        if (restricted) {
            cfg->workspace_trust_restricted = true;
        } else {
            cfg->has_env_policy = true;
            const char* inh = csilk_json_get_string(envp, "inherit");
            if (inh && inh[0]) {
                cfg->env_policy.mode = ai_env_policy_mode_from_string(inh);
            }
            const csilk_json_t* excl = csilk_json_get_array(envp, "exclude");
            if (excl && csilk_json_is_array(excl)) {
                size_t n = csilk_json_array_size(excl);
                for (size_t i = 0; i < n && cfg->env_policy.exclude_count < AI_MAX_ENV_RULES; i++) {
                    const char* pat = csilk_json_string_value(csilk_json_array_get(excl, i));
                    if (pat && pat[0]) {
                        snprintf(cfg->env_policy.exclude[cfg->env_policy.exclude_count++], 64, "%s", pat);
                    }
                }
            }
            const csilk_json_t* incl = csilk_json_get_array(envp, "include");
            if (incl && csilk_json_is_array(incl)) {
                size_t n = csilk_json_array_size(incl);
                for (size_t i = 0; i < n && cfg->env_policy.include_count < AI_MAX_ENV_RULES; i++) {
                    const char* pat = csilk_json_string_value(csilk_json_array_get(incl, i));
                    if (pat && pat[0]) {
                        snprintf(cfg->env_policy.include[cfg->env_policy.include_count++], 64, "%s", pat);
                    }
                }
            }
            const csilk_json_t* set_obj = csilk_json_get_object(envp, "set");
            if (set_obj && csilk_json_is_object(set_obj)) {
                size_t n = csilk_json_object_size(set_obj);
                for (size_t i = 0; i < n; i++) {
                    const char*         k = csilk_json_object_key(set_obj, i);
                    const csilk_json_t* v = csilk_json_object_val(set_obj, i);
                    const char*         vs = v ? csilk_json_string_value(v) : NULL;
                    if (!k || !k[0] || !vs) {
                        continue;
                    }
                    size_t slot = cfg->env_policy.set_count;
                    for (size_t j = 0; j < cfg->env_policy.set_count; j++) {
                        if (strcmp(cfg->env_policy.set_keys[j], k) == 0) {
                            slot = j;
                            break;
                        }
                    }
                    if (slot < AI_MAX_ENV_RULES) {
                        snprintf(cfg->env_policy.set_keys[slot], 64, "%s", k);
                        snprintf(cfg->env_policy.set_vals[slot], 256, "%s", vs);
                        if (slot == cfg->env_policy.set_count) {
                            cfg->env_policy.set_count++;
                        }
                    }
                }
            }
        }
    }
    const char* s = csilk_json_get_string(obj, "profile");
    if (s && s[0]) {
        if (restricted) {
            cfg->workspace_trust_restricted = true;
        } else {
            snprintf(cfg->profile, sizeof(cfg->profile), "%s", s);
        }
    }
    s = csilk_json_get_string(obj, "personality");
    if (s && s[0]) {
        if (strcasecmp(s, "friendly") == 0) {
            snprintf(cfg->personality, sizeof(cfg->personality), "friendly");
        } else if (strcasecmp(s, "terse") == 0) {
            snprintf(cfg->personality, sizeof(cfg->personality), "terse");
        } else {
            snprintf(cfg->personality, sizeof(cfg->personality), "pragmatic");
        }
        cfg->origin_personality = origin;
    }
    s = csilk_json_get_string(obj, "developer_instructions");
    if (s) {
        if (restricted) {
            cfg->workspace_trust_restricted = true;
        } else {
            snprintf(cfg->developer_instructions, sizeof(cfg->developer_instructions), "%s", s);
        }
    }
    s = csilk_json_get_string(obj, "model_instructions_file");
    if (s && s[0]) {
        if (restricted) {
            cfg->workspace_trust_restricted = true;
        } else {
            snprintf(cfg->model_instructions_file, sizeof(cfg->model_instructions_file), "%s", s);
        }
    }
    const csilk_json_t* hooks_obj = csilk_json_get_object(obj, "hooks");
    if (hooks_obj && csilk_json_is_object(hooks_obj)) {
        if (restricted) {
            cfg->workspace_trust_restricted = true;
        } else {
            static const char* const k_ev_snake[13] = {
                "pre_tool_use", "post_tool_use", "stop", "pre_compact", "post_compact",
                "session_start", "session_end", "user_prompt_submit",
                "subagent_start", "subagent_stop", "permission_request",
                "notification", "elicitation"};
            static const char* const k_ev_pascal[13] = {
                "PreToolUse", "PostToolUse", "Stop", "PreCompact", "PostCompact",
                "SessionStart", "SessionEnd", "UserPromptSubmit",
                "SubagentStart", "SubagentStop", "PermissionRequest",
                "Notification", "Elicitation"};
            for (int e = 0; e < 13; e++) {
                const csilk_json_t* node = csilk_json_get(hooks_obj, k_ev_snake[e]);
                if (!node) {
                    node = csilk_json_get(hooks_obj, k_ev_pascal[e]);
                }
                if (!node) {
                    continue;
                }
                char (*dst)[512] = NULL;
                char (*dst_m)[128] = NULL;
                size_t* dst_cnt = NULL;
                if (e == 0) {
                    dst = cfg->hooks.pre_tool_use;
                    dst_m = cfg->hooks.pre_tool_matchers;
                    dst_cnt = &cfg->hooks.pre_tool_use_count;
                } else if (e == 1) {
                    dst = cfg->hooks.post_tool_use;
                    dst_m = cfg->hooks.post_tool_matchers;
                    dst_cnt = &cfg->hooks.post_tool_use_count;
                } else if (e == 2) {
                    dst = cfg->hooks.stop;
                    dst_cnt = &cfg->hooks.stop_count;
                } else if (e == 3) {
                    dst = cfg->hooks.pre_compact;
                    dst_cnt = &cfg->hooks.pre_compact_count;
                } else if (e == 4) {
                    dst = cfg->hooks.post_compact;
                    dst_cnt = &cfg->hooks.post_compact_count;
                } else if (e == 5) {
                    dst = cfg->hooks.session_start;
                    dst_cnt = &cfg->hooks.session_start_count;
                } else if (e == 6) {
                    dst = cfg->hooks.session_end;
                    dst_cnt = &cfg->hooks.session_end_count;
                } else if (e == 7) {
                    dst = cfg->hooks.user_prompt_submit;
                    dst_cnt = &cfg->hooks.user_prompt_submit_count;
                } else if (e == 8) {
                    dst = cfg->hooks.subagent_start;
                    dst_m = cfg->hooks.subagent_start_matchers;
                    dst_cnt = &cfg->hooks.subagent_start_count;
                } else if (e == 9) {
                    dst = cfg->hooks.subagent_stop;
                    dst_m = cfg->hooks.subagent_stop_matchers;
                    dst_cnt = &cfg->hooks.subagent_stop_count;
                } else if (e == 10) {
                    dst = cfg->hooks.permission_request;
                    dst_m = cfg->hooks.permission_request_matchers;
                    dst_cnt = &cfg->hooks.permission_request_count;
                } else if (e == 11) {
                    dst = cfg->hooks.notification;
                    dst_m = cfg->hooks.notification_matchers;
                    dst_cnt = &cfg->hooks.notification_count;
                } else {
                    dst = cfg->hooks.elicitation;
                    dst_m = cfg->hooks.elicitation_matchers;
                    dst_cnt = &cfg->hooks.elicitation_count;
                }
                if (csilk_json_is_string(node)) {
                    const char* cs = csilk_json_string_value(node);
                    if (cs && cs[0] && *dst_cnt < AI_MAX_HOOK_CMDS) {
                        if (dst_m) dst_m[*dst_cnt][0] = '\0';
                        snprintf(dst[(*dst_cnt)++], 512, "%s", cs);
                    }
                } else if (csilk_json_is_array(node)) {
                    size_t hn = csilk_json_array_size(node);
                    for (size_t hi = 0; hi < hn && *dst_cnt < AI_MAX_HOOK_CMDS; hi++) {
                        const csilk_json_t* item = csilk_json_array_get(node, hi);
                        if (csilk_json_is_string(item)) {
                            const char* cs = csilk_json_string_value(item);
                            if (cs && cs[0]) {
                                if (dst_m) dst_m[*dst_cnt][0] = '\0';
                                snprintf(dst[(*dst_cnt)++], 512, "%s", cs);
                            }
                        } else if (csilk_json_is_object(item)) {
                            const char* matcher = csilk_json_get_string(item, "matcher");
                            const char* direct_cmd = csilk_json_get_string(item, "command");
                            if (direct_cmd && direct_cmd[0]) {
                                if (dst_m) {
                                    snprintf(dst_m[*dst_cnt], 128, "%s", matcher ? matcher : "");
                                }
                                snprintf(dst[(*dst_cnt)++], 512, "%s", direct_cmd);
                            }
                            const csilk_json_t* sub_hooks = csilk_json_get_array(item, "hooks");
                            if (sub_hooks && csilk_json_is_array(sub_hooks)) {
                                size_t sn = csilk_json_array_size(sub_hooks);
                                for (size_t si = 0; si < sn && *dst_cnt < AI_MAX_HOOK_CMDS; si++) {
                                    const csilk_json_t* sh = csilk_json_array_get(sub_hooks, si);
                                    const char* scmd = csilk_json_is_string(sh)
                                                           ? csilk_json_string_value(sh)
                                                           : (csilk_json_is_object(sh)
                                                                  ? csilk_json_get_string(sh, "command")
                                                                  : NULL);
                                    if (scmd && scmd[0]) {
                                        if (dst_m) {
                                            snprintf(dst_m[*dst_cnt],
                                                     128,
                                                     "%s",
                                                     matcher ? matcher : "");
                                        }
                                        snprintf(dst[(*dst_cnt)++], 512, "%s", scmd);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    const csilk_json_t* feats = csilk_json_get_object(obj, "features");
    if (feats && csilk_json_is_object(feats)) {
        const csilk_json_t* fv = csilk_json_get(feats, "web_search");
        if (fv && csilk_json_is_bool(fv)) {
            bool want_ws = csilk_json_bool_value(fv);
            if (restricted && want_ws) {
                cfg->workspace_trust_restricted = true;
            } else {
                cfg->has_web_search = true;
                cfg->web_search = want_ws;
                if (!cfg->web_search) {
                    snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "disabled");
                } else if (!cfg->web_search_mode[0] ||
                           strcmp(cfg->web_search_mode, "disabled") == 0) {
                    snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "live");
                }
                cfg->origin_web_search = origin;
            }
        }
        fv = csilk_json_get(feats, "hooks");
        if (fv && csilk_json_is_bool(fv)) {
            bool want_hooks = csilk_json_bool_value(fv);
            if (restricted && !want_hooks) {
                cfg->workspace_trust_restricted = true;
            } else {
                cfg->has_hooks_enabled = true;
                cfg->hooks_enabled = want_hooks;
            }
        }
        fv = csilk_json_get(feats, "mcp_pool");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_mcp_pool = true;
            cfg->mcp_pool = csilk_json_bool_value(fv);
        }
        fv = csilk_json_get(feats, "mcp_lazy_startup");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_mcp_lazy_startup = true;
            cfg->mcp_lazy_startup = csilk_json_bool_value(fv);
        }
        fv = csilk_json_get(feats, "lsp");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_lsp_enabled = true;
            cfg->lsp_enabled = csilk_json_bool_value(fv);
        }
        fv = csilk_json_get(feats, "subagents");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_subagents_enabled = true;
            cfg->subagents_enabled = csilk_json_bool_value(fv);
        }
        fv = csilk_json_get(feats, "auto_compact");
        if (fv && csilk_json_is_bool(fv)) {
            if (!csilk_json_bool_value(fv)) {
                cfg->auto_compact_pct = -1;
            } else if (cfg->auto_compact_pct <= 0) {
                cfg->auto_compact_pct = 80;
            }
        }
        fv = csilk_json_get(feats, "bell");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_bell = true;
            cfg->bell = csilk_json_bool_value(fv);
        }
        fv = csilk_json_get(feats, "thinking");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_thinking = true;
            cfg->enable_thinking = csilk_json_bool_value(fv);
        }
    }

    const csilk_json_t* sa_obj = csilk_json_get_object(obj, "subagents");
    const csilk_json_t* ag_obj = csilk_json_get_object(obj, "agents");
    const csilk_json_t* sa_sources[2] = {ag_obj, sa_obj};
    for (int src_i = 0; src_i < 2; src_i++) {
        const csilk_json_t* cur_sa = sa_sources[src_i];
        if (!cur_sa || !csilk_json_is_object(cur_sa)) {
            continue;
        }
        const csilk_json_t* sv = csilk_json_get(cur_sa, "max_concurrent");
        if (!sv) {
            sv = csilk_json_get(cur_sa, "max_threads");
        }
        if (sv && csilk_json_is_number(sv)) {
            int v = (int)csilk_json_int_value(sv);
            if (v >= 1 && v <= 8) {
                if (restricted && v > 4) {
                    v = 4;
                    cfg->workspace_trust_restricted = true;
                }
                cfg->subagent_max_concurrent = v;
            }
        }
        sv = csilk_json_get(cur_sa, "max_depth");
        if (sv && csilk_json_is_number(sv)) {
            int v = (int)csilk_json_int_value(sv);
            if (v >= 1 && v <= 3) {
                if (restricted && v > 1) {
                    v = 1;
                    cfg->workspace_trust_restricted = true;
                }
                cfg->subagent_max_depth = v;
            }
        }
        sv = csilk_json_get(cur_sa, "default_max_turns");
        if (sv && csilk_json_is_number(sv)) {
            int v = (int)csilk_json_int_value(sv);
            if (v >= 1 && v <= 30) {
                cfg->subagent_default_max_turns = v;
            }
        }
        sv = csilk_json_get(cur_sa, "job_max_runtime_seconds");
        if (sv && csilk_json_is_number(sv)) {
            int v = (int)csilk_json_int_value(sv);
            if (v >= 10 && v <= 3600) {
                cfg->subagent_job_max_runtime_sec = v;
            }
        }
        const char* am = csilk_json_get_string(cur_sa, "auto_mode");
        if (am && am[0]) {
            if (strcasecmp(am, "off") == 0 || strcasecmp(am, "manual") == 0 ||
                strcasecmp(am, "false") == 0 || strcmp(am, "0") == 0) {
                cfg->has_subagent_auto_mode = true;
                snprintf(cfg->subagent_auto_mode, sizeof(cfg->subagent_auto_mode), "off");
            } else if (strcasecmp(am, "aggressive") == 0 || strcasecmp(am, "eager") == 0) {
                cfg->has_subagent_auto_mode = true;
                snprintf(cfg->subagent_auto_mode, sizeof(cfg->subagent_auto_mode), "aggressive");
            } else if (strcasecmp(am, "auto") == 0 || strcasecmp(am, "balanced") == 0 ||
                       strcasecmp(am, "on") == 0 || strcasecmp(am, "true") == 0 ||
                       strcmp(am, "1") == 0) {
                cfg->has_subagent_auto_mode = true;
                snprintf(cfg->subagent_auto_mode, sizeof(cfg->subagent_auto_mode), "auto");
            }
        }
    }

    const csilk_json_t* add_dirs = csilk_json_get_array(obj, "add_dirs");
    if (add_dirs && csilk_json_is_array(add_dirs)) {
        if (restricted) {
            cfg->workspace_trust_restricted = true;
        } else {
            size_t n = csilk_json_array_size(add_dirs);
            for (size_t i = 0; i < n; i++) {
                const csilk_json_t* it = csilk_json_array_get(add_dirs, i);
                const char*         ds = csilk_json_string_value(it);
                if (ds && ds[0]) {
                    pico_cfg_add_extra_dir_unique(cfg, ds);
                }
            }
        }
    }

    const csilk_json_t* rules = ignore_rules ? NULL : csilk_json_get_array(obj, "exec_policy");
    if (rules && csilk_json_is_array(rules)) {
        size_t n = csilk_json_array_size(rules);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* it = csilk_json_array_get(rules, i);
            if (!it || !csilk_json_is_object(it)) {
                continue;
            }
            const char* pfx = csilk_json_get_string(it, "prefix");
            const char* act = csilk_json_get_string(it, "action");
            const char* just = csilk_json_get_string(it, "justification");
            pico_cfg_apply_exec_rule(cfg, pfx, pico_cfg_parse_rule_action(act), just, restricted);
        }
    }
    const csilk_json_t* lsp_obj = csilk_json_get_object(obj, "lsp");
    if (lsp_obj && csilk_json_is_object(lsp_obj)) {
        pico_cfg_apply_lsp_json(cfg, lsp_obj, restricted);
    }
}

#include "cli/tui/coding_tui_priv.h"
#include "cli/config/coding_config.h"
#include "services/ai/coding/context/coding_bg_proc.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool
tui_handle_slash_runtime(tui_app_t* app, const char* line)
{
    if (!app || !line) {
        return false;
    }
    if (strcmp(line, "/clean") == 0) {
        coding_bg_proc_stop_all();
        coding_subagent_close("all", NULL, 0);
        tui_add_system_msg(app, "Stopped all background processes and closed all subagents.");
        return true;
    }
    if (strcmp(line, "/ps") == 0 || strncmp(line, "/ps ", 4) == 0) {
        if (strncmp(line, "/ps stop ", 9) == 0) {
            const char* target = line + 9;
            if (strcmp(target, "all") == 0) {
                coding_bg_proc_stop_all();
                tui_add_system_msg(app, "Stopped all background processes.");
            } else {
                int  ec = -1;
                char perr[256] = {0};
                if (coding_bg_proc_stop(target, &ec, perr, sizeof(perr)) == 0) {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "Stopped background process %s (exit %d).", target, ec);
                    tui_add_system_msg(app, msg);
                } else {
                    tui_add_error_msg(app, perr[0] ? perr : "Failed to stop process.");
                }
            }
            return true;
        }
        coding_bg_proc_info_t infos[8];
        size_t                n = coding_bg_proc_list(infos, 8);
        if (n == 0) {
            tui_add_system_msg(app, "No background processes.");
        } else {
            sbuf_t b = {0};
            sb_printf(&b, "Background processes (%zu):\n", n);
            for (size_t i = 0; i < n; i++) {
                sb_printf(&b,
                          "  %s  pid=%d  %s  %s\n",
                          infos[i].proc_id,
                          (int)infos[i].pid,
                          infos[i].running ? "running" : "exited",
                          infos[i].command);
            }
            sb_append(&b, "Use /ps stop <id|all> to terminate.");
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
        }
        return true;
    }
    if (strcmp(line, "/agents") == 0 || strncmp(line, "/agents ", 8) == 0 ||
        strcmp(line, "/agent") == 0 || strncmp(line, "/agent ", 7) == 0) {
        const char* arg = (strncmp(line, "/agents ", 8) == 0)
                              ? (line + 8)
                              : ((strncmp(line, "/agent ", 7) == 0) ? (line + 7) : "");
        while (*arg == ' ') {
            arg++;
        }
        if (strcmp(arg, "auto") == 0 || strncmp(arg, "auto ", 5) == 0) {
            const char* m = (strncmp(arg, "auto ", 5) == 0) ? arg + 5 : "";
            while (*m == ' ') {
                m++;
            }
            if (!m[0]) {
                char cur[16];
                pthread_mutex_lock(&app->state_lock);
                snprintf(cur,
                         sizeof(cur),
                         "%s",
                         app->subagent_auto_mode[0] ? app->subagent_auto_mode : "auto");
                pthread_mutex_unlock(&app->state_lock);
                char msg[96];
                snprintf(msg, sizeof(msg), "Subagent auto_mode: %s (off | auto | aggressive)", cur);
                tui_add_system_msg(app, msg);
                return true;
            }
            if (!coding_subagent_auto_mode_is_valid(m)) {
                tui_add_error_msg(app, "Invalid auto mode. Use: off | auto | aggressive");
                return true;
            }
            coding_subagent_auto_mode_t parsed = coding_subagent_auto_mode_from_string(m);
            const char*                 norm = coding_subagent_auto_mode_to_string(parsed);
            char                        serr[256] = {0};
            if (pico_coding_config_set_subagent_auto_mode(norm, false, NULL, serr, sizeof(serr)) != 0) {
                tui_add_error_msg(app, serr[0] ? serr : "Failed to save subagents.auto_mode.");
                return true;
            }
            pthread_mutex_lock(&app->state_lock);
            snprintf(app->subagent_auto_mode, sizeof(app->subagent_auto_mode), "%s", norm);
            pthread_mutex_unlock(&app->state_lock);
            coding_subagent_set_auto_mode(parsed);
            char msg[96];
            snprintf(msg, sizeof(msg), "Subagent auto_mode updated to: %s", norm);
            tui_add_system_msg(app, msg);
            return true;
        }
        if (strncmp(arg, "route ", 6) == 0) {
            const char* task_txt = arg + 6;
            while (*task_txt == ' ') {
                task_txt++;
            }
            if (!task_txt[0]) {
                tui_add_error_msg(app, "Usage: /agents route <task>");
                return true;
            }
            char                 ws_copy[PATH_MAX];
            char                 am_copy[16];
            ai_sandbox_mode_t    sb_copy;
            ai_approval_policy_t ap_copy;
            size_t               hcnt = 0;
            size_t               est_tok = 0;
            int                  cw = 0;
            pthread_mutex_lock(&app->state_lock);
            snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
            snprintf(am_copy,
                     sizeof(am_copy),
                     "%s",
                     app->subagent_auto_mode[0] ? app->subagent_auto_mode : "auto");
            sb_copy = app->sandbox;
            ap_copy = app->approval;
            hcnt = app->history ? csilk_json_array_size(app->history) : 0;
            est_tok = app->history ? coding_compact_estimate_history_tokens(app->history) : 0;
            cw = coding_compact_resolve_context_window_for_model(app->context_window, app->model);
            pthread_mutex_unlock(&app->state_lock);

            coding_subagent_route_input_t rin = {
                .workspace_root = ws_copy,
                .user_prompt = task_txt,
                .parent_sandbox = sb_copy,
                .parent_approval = ap_copy,
                .auto_mode = coding_subagent_auto_mode_from_string(am_copy),
                .history_msg_count = hcnt,
                .estimated_context_tokens = est_tok,
                .context_window = cw,
                .subagent_depth = 0,
            };
            coding_subagent_route_t route;
            coding_subagent_route_task(&rin, &route);
            sbuf_t b = {0};
            sb_printf(&b,
                      "Route preview (auto_mode=%s):\n"
                      "  delegate: %s  strategy=%s  confidence=%d%%\n"
                      "  role:     %s%s%s  mode=%s  write_capable=%s\n"
                      "  signals:  %s\n"
                      "  reason:   %s",
                      am_copy,
                      route.should_delegate ? "yes" : "no",
                      coding_subagent_strategy_to_string(route.strategy),
                      route.confidence,
                      route.recommended_role,
                      route.secondary_role[0] ? " + " : "",
                      route.secondary_role[0] ? route.secondary_role : "",
                      ai_sandbox_mode_to_string(route.recommended_mode),
                      route.write_capable ? "yes" : "no",
                      route.matched_signals[0] ? route.matched_signals : "-",
                      route.reason);
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
            return true;
        }
        if (strcmp(arg, "defs") == 0) {
            char ws_copy[PATH_MAX];
            pthread_mutex_lock(&app->state_lock);
            snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
            pthread_mutex_unlock(&app->state_lock);
            coding_subagent_def_t defs[32];
            size_t                dn = coding_subagent_discover_defs(ws_copy, defs, 32);
            sbuf_t                b = {0};
            sb_printf(&b, "Available agent definitions (%zu):\n", dn);
            for (size_t i = 0; i < dn; i++) {
                sb_printf(&b,
                          "  %-12s [%s, %s%s] %s\n",
                          defs[i].name,
                          defs[i].source,
                          ai_sandbox_mode_to_string(defs[i].mode),
                          defs[i].auto_invoke ? "" : ", manual",
                          defs[i].description);
                if (defs[i].when_to_use[0]) {
                    sb_printf(&b, "    when: %s\n", defs[i].when_to_use);
                }
                if (defs[i].triggers[0] && strcmp(defs[i].source, "builtin") != 0) {
                    sb_printf(&b, "    triggers: %s\n", defs[i].triggers);
                }
            }
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
            return true;
        }
        if (strncmp(arg, "stop ", 5) == 0) {
            const char* target = arg + 5;
            while (*target == ' ') {
                target++;
            }
            char serr[256] = {0};
            if (coding_subagent_close(target, serr, sizeof(serr)) == 0) {
                char msg[160];
                snprintf(msg, sizeof(msg), "Closed subagent(s): %s", target);
                tui_add_system_msg(app, msg);
            } else {
                tui_add_error_msg(app, serr[0] ? serr : "Failed to close subagent.");
            }
            return true;
        }
        if (strncmp(arg, "inspect ", 8) == 0) {
            const char* target = arg + 8;
            while (*target == ' ') {
                target++;
            }
            coding_subagent_info_t info;
            char*                  summary = NULL;
            char*                  log = NULL;
            if (coding_subagent_get(target, &info, &summary, &log) != 0) {
                tui_add_error_msg(app, "Subagent not found.");
                return true;
            }
            sbuf_t b = {0};
            sb_printf(&b,
                      "Agent:   %s (%s, %s, %s)\n"
                      "Task:    %s\n"
                      "Stats:   %d turn(s), %d iter(s), %d tool(s), %d tok\n",
                      info.agent_id,
                      info.role,
                      coding_subagent_status_to_string(info.status),
                      ai_sandbox_mode_to_string(info.sandbox_mode),
                      info.task_preview,
                      info.turns_completed,
                      info.iterations_done,
                      info.tool_calls_count,
                      info.total_tokens);
            if (info.error[0]) {
                sb_printf(&b, "Error:   %s\n", info.error);
            }
            if (summary && summary[0]) {
                sb_printf(&b, "\nSummary:\n%s\n", summary);
            }
            if (log && log[0]) {
                sb_printf(&b, "\nLog:\n%s", log);
            }
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
            free(summary);
            free(log);
            return true;
        }
        coding_subagent_info_t infos[CODING_SUBAGENT_MAX_SLOTS];
        size_t                 n = coding_subagent_list(infos, CODING_SUBAGENT_MAX_SLOTS);
        char                   am_cur[16];
        pthread_mutex_lock(&app->state_lock);
        snprintf(am_cur,
                 sizeof(am_cur),
                 "%s",
                 app->subagent_auto_mode[0] ? app->subagent_auto_mode : "auto");
        pthread_mutex_unlock(&app->state_lock);
        if (n == 0) {
            char msg[160];
            snprintf(msg,
                     sizeof(msg),
                     "No active or recent subagents (auto_mode=%s). Use /agents defs, /agents auto <mode>, or /agents route <task>.",
                     am_cur);
            tui_add_system_msg(app, msg);
        } else {
            sbuf_t b = {0};
            sb_printf(&b, "Subagents (%zu, auto_mode=%s):\n", n, am_cur);
            for (size_t i = 0; i < n; i++) {
                sb_printf(&b,
                          "  %s  %-10s  %-9s  %dT/%dI/%dtok  %s%s\n",
                          infos[i].agent_id,
                          infos[i].role,
                          coding_subagent_status_to_string(infos[i].status),
                          infos[i].turns_completed,
                          infos[i].iterations_done,
                          infos[i].total_tokens,
                          infos[i].current_tool[0] ? "-> " : "",
                          infos[i].current_tool[0] ? infos[i].current_tool : infos[i].task_preview);
            }
            sb_append(&b, "Use /agents inspect <id>, /agents stop <id|all>, /agents auto <mode>, /agents route <task>, or /agents defs.");
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
        }
        return true;
    }
    if (strncmp(line, "/add-dir ", 9) == 0) {
        const char* darg = line + 9;
        while (*darg == ' ') {
            darg++;
        }
        char        real[PATH_MAX];
        struct stat st;
        if (!darg[0] || !realpath(darg, real) || stat(real, &st) != 0 || !S_ISDIR(st.st_mode)) {
            tui_add_error_msg(app, "Directory does not exist.");
            return true;
        }
        pthread_mutex_lock(&app->state_lock);
        bool exists = false;
        for (size_t i = 0; i < app->extra_writable_dir_count; i++) {
            if (strcmp(app->extra_writable_dirs[i], real) == 0) {
                exists = true;
                break;
            }
        }
        if (!exists && app->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS) {
            snprintf(app->extra_writable_dirs[app->extra_writable_dir_count++], PATH_MAX, "%s", real);
            char msg[PATH_MAX + 64];
            snprintf(msg, sizeof(msg), "Added writable directory: %s", real);
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
        } else if (exists) {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Directory already in extra writable dirs.");
        } else {
            tui_add_entry_locked(app, ENTRY_ERROR, "Error", "Max extra writable directories reached.");
        }
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        return true;
    }
    if (strcmp(line, "/config") == 0) {
        char ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        pico_coding_config_t cfg;
        pico_coding_config_load(ws_copy, NULL, &cfg);
        ai_shell_env_policy_t ep;
        coding_shell_env_policy_get(&ep);
        ai_exec_policy_rule_t rules[AI_MAX_EXEC_POLICY_RULES];
        size_t                rcnt = coding_exec_policy_get_rules(rules, AI_MAX_EXEC_POLICY_RULES);
        char                  ws_buf[32];
        char                  msg[1280];
        pthread_mutex_lock(&app->state_lock);
        tui_web_status_label(app, ws_buf, sizeof(ws_buf));
        snprintf(msg,
                 sizeof(msg),
                 "Provider/Model:   %s / %s (effort: %s)\n"
                 "Sandbox/Approval: %s / %s (%s, net: %s)\n"
                 "Web search:       %s | Auto-compact: %d%% | Bell: %s | Mouse: %s\n"
                 "Max turns:        %d\n"
                 "Env policy:       %s | ExecPolicy rules: %zu | History: %s\n"
                 "Verbosity:        %s | Doc budget: %d bytes\n"
                 "Notify hook:      %s\n"
                 "Extra write dirs: %zu",
                 app->provider[0] ? app->provider : "(default)",
                 app->model[0] ? app->model : "(default)",
                 app->reasoning_effort[0] ? app->reasoning_effort : "auto",
                 ai_sandbox_mode_to_string(app->sandbox),
                 ai_approval_policy_to_string(app->approval),
                 tui_sandbox_backend_label(app),
                 (cfg.has_sandbox_network && cfg.sandbox_network_access) ? "allow" : "blocked",
                 ws_buf,
                 app->auto_compact_pct > 0 ? app->auto_compact_pct : 0,
                 app->enable_bell ? "on" : "off",
                 app->mouse_scroll_enabled ? "on" : "off",
                 app->max_turns > 0 ? app->max_turns : AI_CODING_DEFAULT_MAX_TURNS,
                 ai_env_policy_mode_to_string(ep.mode),
                 rcnt,
                 app->history_disabled ? "none" : "save-all",
                 cfg.model_verbosity[0] ? cfg.model_verbosity : "default",
                 cfg.project_doc_max_bytes > 0 ? cfg.project_doc_max_bytes : 32768,
                 app->notify_cmd[0] ? app->notify_cmd : "(none)",
                 app->extra_writable_dir_count);
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return true;
    }
    if (strcmp(line, "/debug-config") == 0) {
        char ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);

        pico_coding_config_load_opts_t lopts = {0};
        pico_coding_config_get_default_load_opts(&lopts);
        pico_coding_config_t cfg;
        pico_coding_config_load(ws_copy, NULL, &cfg);
        sbuf_t b = {0};
        sb_printf(&b, "Workspace: %s\n", ws_copy);
        sb_printf(&b,
                  "Trust:     %s (restricted: %s) | strict=%s | ignore_user=%s | ignore_rules=%s\n",
                  cfg.workspace_trust_level[0] ? cfg.workspace_trust_level : "unset",
                  cfg.workspace_trust_restricted ? "yes" : "no",
                  lopts.strict ? "yes" : "no",
                  lopts.ignore_user_config ? "yes" : "no",
                  lopts.ignore_rules ? "yes" : "no");
        if (cfg.requirements_enforced) {
            sb_printf(&b, "Reqs:      enforced (%s)\n", cfg.requirements_path);
        }
        sb_append(&b, "Config layers:\n");
        const char* env_ph = getenv("PICO_AGENT_HOME");
        const char* home = getenv("HOME");
        char        ph[PATH_MAX] = {0};
        if (env_ph && env_ph[0]) {
            snprintf(ph, sizeof(ph), "%s", env_ph);
        } else if (home && home[0]) {
            snprintf(ph, sizeof(ph), "%s/.pico-agent", home);
        }
        char lpath[PATH_MAX + 64];
        if (!env_ph && home && home[0]) {
            snprintf(lpath, sizeof(lpath), "%s/.codex/config.toml", home);
            sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
        }
        if (ph[0]) {
            snprintf(lpath, sizeof(lpath), "%s/config.toml", ph);
            sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
            snprintf(lpath, sizeof(lpath), "%s/config.json", ph);
            sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
        }
        snprintf(lpath, sizeof(lpath), "%s/.codex/config.toml", ws_copy);
        sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
        snprintf(lpath, sizeof(lpath), "%s/.pico-agent/config.toml", ws_copy);
        sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);
        snprintf(lpath, sizeof(lpath), "%s/.pico-agent/config.json", ws_copy);
        sb_printf(&b, "  [%s] %s\n", access(lpath, R_OK) == 0 ? "loaded" : "absent", lpath);

        coding_local_mcp_server_info_t mcps[32];
        size_t                         mcp_cnt = coding_local_mcp_list_servers(ws_copy, mcps, 32);
        char                           inst_paths[34][PATH_MAX];
        size_t                         inst_cnt = coding_discover_instruction_files(ws_copy, inst_paths, 34);
        sb_printf(&b,
                  "Policy:    backend=%s (landlock abi=%d) | net=%s | mouse=%s | history=%s | verbosity=%s | doc_max=%d\n"
                  "Counts:    rules=%zu | hooks=%zu | mcp_servers=%zu | instructions=%zu\n",
                  tui_sandbox_backend_label(app),
                  app->landlock_abi,
                  (cfg.has_sandbox_network && cfg.sandbox_network_access) ? "allow" : "blocked",
                  cfg.tui_mouse_scroll ? "on" : "off",
                  cfg.history_disabled ? "none" : "save-all",
                  cfg.model_verbosity[0] ? cfg.model_verbosity : "default",
                  cfg.project_doc_max_bytes > 0 ? cfg.project_doc_max_bytes : 32768,
                  cfg.exec_rule_count,
                  coding_hooks_total_count(),
                  mcp_cnt,
                  inst_cnt);
        sb_append(&b, "Instruction files:\n");
        if (inst_cnt == 0) {
            sb_append(&b, "  (none)");
        } else {
            for (size_t i = 0; i < inst_cnt; i++) {
                sb_printf(&b, "  - %s%s", inst_paths[i], i + 1 < inst_cnt ? "\n" : "");
            }
        }
        tui_add_system_msg(app, b.data ? b.data : "");
        sb_free(&b);
        return true;
    }
    return false;
}

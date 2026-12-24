#include "cli/tui/coding_tui_priv.h"
#include "cli/config/coding_config.h"
#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

bool
tui_handle_slash_ops(tui_app_t* app, const char* line)
{
    if (strcmp(line, "/undo") == 0 || strncmp(line, "/undo ", 6) == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /undo while a task is running.");
            return true;
        }
        int steps = 1;
        if (strncmp(line, "/undo ", 6) == 0) {
            steps = atoi(line + 6);
            if (steps < 1) {
                steps = 1;
            }
            if (steps > PICO_UNDO_MAX_TURNS) {
                steps = PICO_UNDO_MAX_TURNS;
            }
        }
        int    total_files = 0;
        int    undone_turns = 0;
        char   last_summary[512] = {0};
        size_t hlen = 0;
        pthread_mutex_lock(&app->state_lock);
        for (int s = 0; s < steps; s++) {
            char summary[512] = {0};
            hlen = app->history ? csilk_json_array_size(app->history) : 0;
            int cnt = pico_undo_pop_and_restore(&app->undo_stack, summary, sizeof(summary), &hlen);
            if (cnt <= 0) {
                break;
            }
            total_files += cnt;
            undone_turns++;
            snprintf(last_summary, sizeof(last_summary), "%s", summary);
            if (app->history && hlen < csilk_json_array_size(app->history)) {
                csilk_json_t* next = csilk_json_array();
                for (size_t i = 0; i < hlen; i++) {
                    csilk_json_t* it = csilk_json_array_get(app->history, i);
                    if (it) {
                        csilk_json_array_append(next, csilk_json_copy(it));
                    }
                }
                csilk_json_free(app->history);
                app->history = next;
            }
        }
        if (total_files > 0) {
            tui_save_session_locked(app);
            char msg[640];
            if (undone_turns == 1) {
                snprintf(msg, sizeof(msg), "Undid %d file(s): %s", total_files, last_summary);
            } else {
                snprintf(msg, sizeof(msg), "Undid %d file(s) across %d turn(s): %s", total_files, undone_turns, last_summary);
            }
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
        } else {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Nothing to undo.");
        }
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        if (total_files > 0) {
            tui_refresh_git_summary(app);
        }
        return true;
    }
    if (strcmp(line, "/compact") == 0 || strncmp(line, "/compact ", 9) == 0) {
        const char* focus = (strncmp(line, "/compact ", 9) == 0) ? line + 9 : "";
        tui_start_compact(app, focus);
        return true;
    }
    if (strcmp(line, "/fork") == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /fork while a task is running.");
            return true;
        }
        char old_id[64] = {0};
        char msg[192];
        pthread_mutex_lock(&app->state_lock);
        snprintf(old_id, sizeof(old_id), "%s", app->session_id);
        pico_cli_session_generate_id(app->session_id, sizeof(app->session_id));
        tui_save_session_locked(app);
        snprintf(msg, sizeof(msg), "Forked session %s -> %s.", old_id, app->session_id);
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        return true;
    }
    if (strcmp(line, "/rewind") == 0) {
        tui_modal_open_rewind(app);
        return true;
    }
    if (strcmp(line, "/prompts") == 0) {
        tui_modal_open_prompts(app);
        return true;
    }
    if (strncmp(line, "/rename ", 8) == 0 || strncmp(line, "/title ", 7) == 0) {
        const char* title = (strncmp(line, "/title ", 7) == 0) ? (line + 7) : (line + 8);
        while (*title == ' ') {
            title++;
        }
        if (!title[0]) {
            tui_add_error_msg(app, "Usage: /rename <title> (or /title <title>)");
            return true;
        }
        char msg[192];
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->session_title, sizeof(app->session_title), "%.127s", title);
        tui_save_session_locked(app);
        snprintf(msg, sizeof(msg), "Session renamed to: %s", app->session_title);
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        return true;
    }
    if (strcmp(line, "/rules") == 0 || strncmp(line, "/rules ", 7) == 0) {
        if (strcmp(line, "/rules") == 0 || strcmp(line, "/rules list") == 0) {
            ai_exec_policy_rule_t rules[AI_MAX_EXEC_POLICY_RULES];
            size_t rcnt = coding_exec_policy_get_rules(rules, AI_MAX_EXEC_POLICY_RULES);
            if (rcnt == 0) {
                tui_add_system_msg(app, "No exec_policy rules active. Use /rules allow|prompt|forbid <prefix>");
            } else {
                sbuf_t b = {0};
                sb_append(&b, "Active exec_policy rules:\n");
                for (size_t i = 0; i < rcnt; i++) {
                    const char* a = rules[i].action == AI_EXEC_RULE_ALLOW ? "allow" :
                                    (rules[i].action == AI_EXEC_RULE_FORBID ? "forbid" : "prompt");
                    if (rules[i].justification[0]) {
                        sb_printf(&b, "  %-8s %s (%s)\n", a, rules[i].prefix, rules[i].justification);
                    } else {
                        sb_printf(&b, "  %-8s %s\n", a, rules[i].prefix);
                    }
                }
                tui_add_system_msg(app, b.data ? b.data : "");
                sb_free(&b);
            }
            return true;
        }
        const char* arg = line + 7;
        while (*arg == ' ') arg++;
        const char* sp = strchr(arg, ' ');
        if (!sp) {
            tui_add_error_msg(app, "Usage: /rules [list | allow|prompt|forbid|remove <prefix>]");
            return true;
        }
        size_t alen = (size_t)(sp - arg);
        char   act_s[32] = {0};
        if (alen >= sizeof(act_s)) alen = sizeof(act_s) - 1;
        memcpy(act_s, arg, alen);
        const char* prefix = sp + 1;
        while (*prefix == ' ') prefix++;
        if (!prefix[0]) {
            tui_add_error_msg(app, "Rule prefix cannot be empty.");
            return true;
        }
        char ws_copy[PATH_MAX];
        char err[256] = {0};
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        if (strcasecmp(act_s, "remove") == 0 || strcasecmp(act_s, "rm") == 0) {
            if (pico_coding_config_remove_exec_rule(prefix, false, ws_copy, err, sizeof(err)) != 0) {
                tui_add_error_msg(app, err[0] ? err : "Failed to remove rule.");
            } else {
                tui_reload_exec_policy_from_disk(app);
                char msg[256];
                snprintf(msg, sizeof(msg), "Removed exec_policy rule: %s", prefix);
                tui_add_system_msg(app, msg);
            }
            return true;
        }
        ai_exec_rule_action_t act = AI_EXEC_RULE_NONE;
        if (strcasecmp(act_s, "allow") == 0) act = AI_EXEC_RULE_ALLOW;
        else if (strcasecmp(act_s, "prompt") == 0) act = AI_EXEC_RULE_PROMPT;
        else if (strcasecmp(act_s, "forbid") == 0 || strcasecmp(act_s, "deny") == 0) act = AI_EXEC_RULE_FORBID;
        if (act == AI_EXEC_RULE_NONE) {
            tui_add_error_msg(app, "Invalid action (expected allow|prompt|forbid|remove).");
            return true;
        }
        if (pico_coding_config_persist_exec_rule(prefix, act, false, ws_copy, err, sizeof(err)) != 0) {
            tui_add_error_msg(app, err[0] ? err : "Failed to save rule.");
        } else {
            tui_reload_exec_policy_from_disk(app);
            char msg[256];
            snprintf(msg, sizeof(msg), "Saved exec_policy rule: %s %s", act_s, prefix);
            tui_add_system_msg(app, msg);
        }
        return true;
    }
    if (strcmp(line, "/skills") == 0) {
        tui_modal_open_skills(app);
        return true;
    }
    if (strcmp(line, "/plan") == 0 || strncmp(line, "/plan ", 6) == 0) {
        pthread_mutex_lock(&app->state_lock);
        app->sandbox = AI_SANDBOX_READ_ONLY;
        app->approval = AI_APPROVAL_ON_REQUEST;
        app->plan_mode = true;
        tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Mode set to PLAN (read-only + on-request)");
        pthread_mutex_unlock(&app->state_lock);
        app->dirty = true;
        if (strncmp(line, "/plan ", 6) == 0) {
            const char* task = line + 6;
            while (*task == ' ' || *task == '\t') {
                task++;
            }
            if (*task) {
                if (tui_is_running(app)) {
                    tui_add_system_msg(app, "Task is already running; prompt not submitted.");
                } else {
                    tui_start_turn(app, task);
                }
            }
        }
        return true;
    }
    if (strcmp(line, "/personality") == 0) {
        tui_modal_open_personality(app);
        return true;
    }
    if (strncmp(line, "/personality ", 13) == 0) {
        const char* p = line + 13;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strcmp(p, "pragmatic") != 0 && strcmp(p, "friendly") != 0 && strcmp(p, "terse") != 0) {
            tui_add_system_msg(app, "Usage: /personality [pragmatic|friendly|terse]");
            return true;
        }
        char err[256] = {0};
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->personality, sizeof(app->personality), "%s", p);
        pthread_mutex_unlock(&app->state_lock);
        coding_context_set_overrides(p, NULL, NULL);
        (void)pico_coding_config_set_key("personality", p, false, NULL, err, sizeof(err));
        char msg[128];
        snprintf(msg, sizeof(msg), "Personality set to '%s'.", p);
        tui_add_system_msg(app, msg);
        return true;
    }
    if (strcmp(line, "/features") == 0 || strcmp(line, "/experimental") == 0) {
        tui_modal_open_features(app);
        return true;
    }
    if (strcmp(line, "/theme") == 0) {
        tui_modal_open_theme(app);
        return true;
    }
    if (strncmp(line, "/theme ", 7) == 0) {
        const char* t = line + 7;
        while (*t == ' ' || *t == '\t') {
            t++;
        }
        if (strcmp(t, "list") == 0) {
            size_t             cnt = 0;
            const tui_theme_t* list = tui_theme_list(&cnt);
            const char*        cur = tui_theme_get(app->theme)->name;
            sbuf_t             b = {0};
            sb_printf(&b, "Built-in themes (%zu):\n", cnt);
            for (size_t i = 0; i < cnt; i++) {
                bool active = (strcmp(cur, list[i].name) == 0);
                sb_printf(&b,
                          "  %s %-11s %s%s",
                          active ? "*" : " ",
                          list[i].name,
                          list[i].desc,
                          (i + 1 < cnt) ? "\n" : "");
            }
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
            return true;
        }
        const char* canonical = tui_theme_normalize(t);
        if (!canonical) {
            char names[256];
            tui_theme_format_names(names, sizeof(names), "|");
            char msg[320];
            snprintf(msg, sizeof(msg), "Usage: /theme [%s|list]", names);
            tui_add_system_msg(app, msg);
            return true;
        }
        pthread_mutex_lock(&app->state_lock);
        snprintf(app->theme, sizeof(app->theme), "%s", canonical);
        pthread_mutex_unlock(&app->state_lock);
        char err[256] = {0};
        (void)pico_coding_config_set_key("tui_theme", canonical, false, NULL, err, sizeof(err));
        char msg[96];
        snprintf(msg, sizeof(msg), "Theme set to '%s'.", canonical);
        tui_add_system_msg(app, msg);
        return true;
    }
    if (strcmp(line, "/statusline") == 0) {
        tui_modal_open_statusline(app);
        return true;
    }
    if (strncmp(line, "/statusline ", 12) == 0) {
        const char* s = line + 12;
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        char msg[128];
        pthread_mutex_lock(&app->state_lock);
        if (strcmp(s, "git") == 0) {
            app->status_show_git = !app->status_show_git;
            snprintf(msg, sizeof(msg), "Statusline git: %s", app->status_show_git ? "on" : "off");
        } else if (strcmp(s, "tokens") == 0) {
            app->status_show_tokens = !app->status_show_tokens;
            snprintf(msg, sizeof(msg), "Statusline tokens: %s", app->status_show_tokens ? "on" : "off");
        } else if (strcmp(s, "effort") == 0) {
            app->status_show_effort = !app->status_show_effort;
            snprintf(msg, sizeof(msg), "Statusline effort: %s", app->status_show_effort ? "on" : "off");
        } else if (strcmp(s, "reset") == 0) {
            app->status_show_git = true;
            app->status_show_tokens = true;
            app->status_show_effort = true;
            snprintf(msg, sizeof(msg), "Statusline reset to all segments enabled.");
        } else {
            snprintf(msg, sizeof(msg), "Usage: /statusline [git|tokens|effort|reset]");
        }
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return true;
    }
    if (strcmp(line, "/find") == 0) {
        tui_modal_open_find(app);
        return true;
    }
    if (strncmp(line, "/find ", 6) == 0) {
        const char* q = line + 6;
        while (*q == ' ' || *q == '\t') {
            q++;
        }
        if (!q[0]) {
            tui_modal_open_find(app);
            return true;
        }
        size_t hits = 0;
        size_t last_idx = 0;
        pthread_mutex_lock(&app->state_lock);
        for (size_t i = 0; i < app->entry_count; i++) {
            const tui_entry_t* e = &app->entries[i];
            if ((e->title[0] && strcasestr(e->title, q) != NULL) ||
                (e->text.data && strcasestr(e->text.data, q) != NULL) ||
                (e->output.data && strcasestr(e->output.data, q) != NULL)) {
                hits++;
                last_idx = i;
            }
        }
        pthread_mutex_unlock(&app->state_lock);
        char msg[256];
        snprintf(msg, sizeof(msg), "Found %zu match(es) for '%.120s'.", hits, q);
        tui_add_system_msg(app, msg);
        if (hits > 0) {
            pthread_mutex_lock(&app->state_lock);
            app->scroll_target_entry = (int)last_idx;
            snprintf(app->find_status, sizeof(app->find_status), "%s", msg);
            pthread_mutex_unlock(&app->state_lock);
            app->dirty = true;
        }
        return true;
    }
    if (strncmp(line, "/steer ", 7) == 0) {
        const char* msg = line + 7;
        while (*msg == ' ' || *msg == '\t') {
            msg++;
        }
        if (!msg[0]) {
            tui_add_system_msg(app, "Usage: /steer <instruction>");
            return true;
        }
        if (tui_is_running(app)) {
            pthread_mutex_lock(&app->state_lock);
            if (app->steer_prompt.len > 0) {
                sb_append(&app->steer_prompt, "\n");
            }
            sb_append(&app->steer_prompt, msg);
            app->dirty = true;
            pthread_mutex_unlock(&app->state_lock);
            tui_add_system_msg(app, "Steer message queued for next tool boundary.");
        } else {
            tui_start_turn(app, msg);
        }
        return true;
    }
    if (strcmp(line, "/hooks") == 0) {
        ai_coding_hooks_t hk;
        coding_hooks_get(&hk);
        bool   en = coding_hooks_is_enabled();
        sbuf_t b = {0};
        sb_printf(&b, "Lifecycle hooks: %s\n", en ? "enabled" : "disabled");
        sb_printf(&b, "  SessionStart     (%zu)\n", hk.session_start_count);
        for (size_t i = 0; i < hk.session_start_count; i++) {
            sb_printf(&b, "    - %s\n", hk.session_start[i]);
        }
        sb_printf(&b, "  UserPromptSubmit (%zu)\n", hk.user_prompt_submit_count);
        for (size_t i = 0; i < hk.user_prompt_submit_count; i++) {
            sb_printf(&b, "    - %s\n", hk.user_prompt_submit[i]);
        }
        sb_printf(&b, "  PreToolUse       (%zu)\n", hk.pre_tool_use_count);
        for (size_t i = 0; i < hk.pre_tool_use_count; i++) {
            if (hk.pre_tool_matchers[i][0]) {
                sb_printf(&b, "    - [%s] %s\n", hk.pre_tool_matchers[i], hk.pre_tool_use[i]);
            } else {
                sb_printf(&b, "    - %s\n", hk.pre_tool_use[i]);
            }
        }
        sb_printf(&b, "  PostToolUse      (%zu)\n", hk.post_tool_use_count);
        for (size_t i = 0; i < hk.post_tool_use_count; i++) {
            if (hk.post_tool_matchers[i][0]) {
                sb_printf(&b, "    - [%s] %s\n", hk.post_tool_matchers[i], hk.post_tool_use[i]);
            } else {
                sb_printf(&b, "    - %s\n", hk.post_tool_use[i]);
            }
        }
        sb_printf(&b, "  Stop             (%zu)\n", hk.stop_count);
        for (size_t i = 0; i < hk.stop_count; i++) {
            sb_printf(&b, "    - %s\n", hk.stop[i]);
        }
        sb_printf(&b, "  PreCompact       (%zu)\n", hk.pre_compact_count);
        for (size_t i = 0; i < hk.pre_compact_count; i++) {
            sb_printf(&b, "    - %s\n", hk.pre_compact[i]);
        }
        sb_printf(&b, "  PostCompact      (%zu)\n", hk.post_compact_count);
        for (size_t i = 0; i < hk.post_compact_count; i++) {
            sb_printf(&b, "    - %s\n", hk.post_compact[i]);
        }
        sb_append(&b, "  Note: workspace hooks are ignored when workspace trust_level is restricted.");
        tui_add_system_msg(app, b.data ? b.data : "No hooks configured.");
        sb_free(&b);
        return true;
    }
    if (strcmp(line, "/mcp") == 0) {
        tui_modal_open_mcp(app);
        return true;
    }
    if (strcmp(line, "/status") == 0 || strcmp(line, "/stats") == 0 || strcmp(line, "/cost") == 0) {
        char                           ws_copy[PATH_MAX];
        char                           inst_paths[34][PATH_MAX];
        coding_skill_meta_t            sk_tmp[64];
        coding_local_mcp_server_info_t mcp_tmp[32];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        size_t inst_cnt = coding_discover_instruction_files(ws_copy, inst_paths, 34);
        size_t sk_cnt = coding_skills_discover(ws_copy, sk_tmp, 64);
        coding_prompt_meta_t pr_tmp[64];
        size_t pr_cnt = coding_prompts_discover(ws_copy, pr_tmp, 64);
        size_t mcp_cnt = coding_local_mcp_list_servers(ws_copy, mcp_tmp, 32);
        ai_exec_policy_rule_t r_tmp[AI_MAX_EXEC_POLICY_RULES];
        size_t rule_cnt = coding_exec_policy_get_rules(r_tmp, AI_MAX_EXEC_POLICY_RULES);
        char   trust_lvl[16] = {0};
        pico_coding_config_get_trust(ws_copy, trust_lvl, sizeof(trust_lvl));
        coding_bg_proc_info_t bg_tmp[8];
        size_t                bg_cnt = coding_bg_proc_list(bg_tmp, 8);
        coding_subagent_info_t sa_tmp[CODING_SUBAGENT_MAX_SLOTS];
        size_t                 sa_cnt = coding_subagent_list(sa_tmp, CODING_SUBAGENT_MAX_SLOTS);
        size_t                 sa_run = 0;
        for (size_t si = 0; si < sa_cnt; si++) {
            if (sa_tmp[si].status == CODING_SUBAGENT_RUNNING) {
                sa_run++;
            }
        }
        coding_subagent_def_t sa_defs[32];
        size_t                sa_def_cnt = coding_subagent_discover_defs(ws_copy, sa_defs, 32);

        size_t hook_cnt = coding_hooks_total_count();
        char msg[PATH_MAX + 1344];
        char ws_buf[32];
        pthread_mutex_lock(&app->state_lock);
        tui_web_status_label(app, ws_buf, sizeof(ws_buf));
        snprintf(msg,
                 sizeof(msg),
                 "Session:   %s%s%s%s\n"
                 "Workspace: %s (trust: %s)\n"
                 "Mode:      %s / %s (%s)\n"
                 "Model:     %s%s%s (effort: %s, personality: %s, theme: %s)\n"
                 "Context:   %zu AGENTS.md | Skills: %zu | Prompts: %zu | MCP: %zu | Rules: %zu | Add-dirs: %zu\n"
                 "Runtime:   Web search: %s | Hooks: %zu (%s) | MCP pool: %s | Bg: %zu | Subagents: %zu/%zu (%zu defs) | Undo: %zu | Compact: %d%%\n"
                 "Messages:  %zu (~%zu eff. ctx tokens / %d win, compacted %d×)\n"
                 "Usage:     %d turns, %d tools, %d tok (%d in / %d cached / %d out / %d reasoning), $%.4f",
                 app->session_id,
                 app->session_title[0] ? " — " : "",
                 app->session_title,
                 app->ephemeral ? " (ephemeral)" : "",
                 app->workspace_root,
                 trust_lvl[0] ? trust_lvl : "unset",
                 ai_sandbox_mode_to_string(app->sandbox),
                 ai_approval_policy_to_string(app->approval),
                 tui_sandbox_backend_label(app),
                 app->provider[0] ? app->provider : "default",
                 app->model[0] ? "/" : "",
                 app->model[0] ? app->model : "",
                 app->reasoning_effort[0] ? app->reasoning_effort : "auto",
                 app->personality[0] ? app->personality : "pragmatic",
                 tui_theme_get(app->theme)->name,
                 inst_cnt,
                 sk_cnt,
                 pr_cnt,
                 mcp_cnt,
                 rule_cnt,
                 app->extra_writable_dir_count,
                 ws_buf,
                 hook_cnt,
                 coding_hooks_is_enabled() ? "on" : "off",
                 coding_local_mcp_is_pool_enabled() ? "on" : "off",
                 bg_cnt,
                 sa_run,
                 sa_cnt,
                 sa_def_cnt,
                 app->undo_stack.turn_count,
                 app->auto_compact_pct > 0 ? app->auto_compact_pct : 0,
                 app->history ? csilk_json_array_size(app->history) : 0,
                 coding_compact_effective_context_tokens(
                     coding_compact_estimate_history_tokens(app->history),
                     app->last_prompt_tokens),
                 coding_compact_resolve_context_window_for_model(app->context_window, app->model),
                 app->compact_count,
                 app->turn_count,
                 app->session_tool_calls,
                 app->session_total_tokens,
                 app->session_prompt_tokens,
                 app->session_cached_tokens,
                 app->session_completion_tokens,
                 app->session_reasoning_tokens,
                 app->session_cost);
        pthread_mutex_unlock(&app->state_lock);
        tui_add_system_msg(app, msg);
        return true;
    }
    if (strcmp(line, "/sessions") == 0 || strcmp(line, "/sessions all") == 0) {
        bool                    all = (strcmp(line, "/sessions all") == 0);
        char                    ws_filter[PATH_MAX];
        pico_cli_session_meta_t items[12];
        pthread_mutex_lock(&app->state_lock);
        app->last_sessions_all = all;
        snprintf(ws_filter, sizeof(ws_filter), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        int cnt = pico_cli_session_list(all ? NULL : ws_filter, items, 12);
        if (cnt == 0) {
            tui_add_system_msg(app, "No saved sessions found.");
        } else {
            sbuf_t b = {0};
            sb_printf(&b, "Saved sessions (%s):\n", all ? "all workspaces" : "this workspace");
            for (int i = 0; i < cnt; i++) {
                if (items[i].git_branch[0]) {
                    sb_printf(&b,
                              "  [%d] %s  [%s] (%d msgs, %d tok)  %s\n",
                              i + 1,
                              items[i].id,
                              items[i].git_branch,
                              items[i].message_count,
                              items[i].total_tokens,
                              items[i].title[0] ? items[i].title : "(untitled)");
                } else {
                    sb_printf(&b,
                              "  [%d] %s  (%d msgs, %d tok)  %s\n",
                              i + 1,
                              items[i].id,
                              items[i].message_count,
                              items[i].total_tokens,
                              items[i].title[0] ? items[i].title : "(untitled)");
                }
            }
            sb_append(&b, "Use /resume <index|id> to switch.");
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
        }
        return true;
    }
    if (strcmp(line, "/resume") == 0) {
        tui_modal_open_resume(app);
        return true;
    }
    if (strncmp(line, "/resume ", 8) == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /resume while a task is running.");
            return true;
        }
        const char* arg = line + 8;
        char        target[64] = {0};
        int         idx = atoi(arg);
        if (idx > 0 && idx <= 12) {
            pico_cli_session_meta_t items[12];
            char                    ws_copy[PATH_MAX];
            bool                    use_all = false;
            pthread_mutex_lock(&app->state_lock);
            use_all = app->last_sessions_all;
            snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
            pthread_mutex_unlock(&app->state_lock);
            int cnt = pico_cli_session_list(use_all ? NULL : ws_copy, items, 12);
            if (idx <= cnt) {
                snprintf(target, sizeof(target), "%s", items[idx - 1].id);
            }
        }
        if (!target[0]) {
            snprintf(target, sizeof(target), "%s", arg);
        }
        pico_cli_session_meta_t loaded;
        csilk_json_t*           lhist = NULL;
        if (pico_cli_session_load(target, &loaded, &lhist) == 0 && lhist) {
            pthread_mutex_lock(&app->state_lock);
            csilk_json_free(app->history);
            app->history = lhist;
            snprintf(app->session_id, sizeof(app->session_id), "%s", loaded.id);
            if (loaded.model[0]) {
                snprintf(app->model, sizeof(app->model), "%s", loaded.model);
            }
            if (loaded.provider[0]) {
                snprintf(app->provider, sizeof(app->provider), "%s", loaded.provider);
            }
            app->session_total_tokens = loaded.total_tokens;
            app->compact_count = loaded.compact_count;
            app->last_prompt_tokens = loaded.last_prompt_tokens;
            app->active_plan_json[0] = '\0';
            app->turn_plan_active = false;
            app->has_running_subagents = false;
            app->turn_ignored_sa_count = 0;
            app->session_cost = loaded.total_cost;
            pico_undo_stack_clear(&app->undo_stack);
            tui_rebuild_transcript_from_history_locked(app);
            char msg[160];
            snprintf(msg,
                     sizeof(msg),
                     "Resumed session %s (%zu messages).",
                     app->session_id,
                     csilk_json_array_size(app->history));
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", msg);
            app->last_turn_failed = false;
            sb_clear(&app->last_failed_prompt);
            sb_clear(&app->last_failed_display_prompt);
            app->last_failed_image_count = 0;
            pthread_mutex_unlock(&app->state_lock);
        } else {
            char msg[160];
            snprintf(msg, sizeof(msg), "Session not found: %s", arg);
            tui_add_error_msg(app, msg);
        }
        return true;
    }
    if (strcmp(line, "/export") == 0 || strncmp(line, "/export ", 8) == 0) {
        char out_path[PATH_MAX + 128];
        char ws_copy[PATH_MAX];
        char model_copy[128];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        snprintf(model_copy, sizeof(model_copy), "%s", app->model);
        if (strncmp(line, "/export ", 8) == 0 && line[8]) {
            if (line[8] == '/') {
                snprintf(out_path, sizeof(out_path), "%s", line + 8);
            } else {
                snprintf(out_path, sizeof(out_path), "%s/%s", ws_copy, line + 8);
            }
        } else {
            snprintf(out_path, sizeof(out_path), "%s/pico-session-%s.md", ws_copy, app->session_id);
        }
        int rc = pico_cli_export_markdown(out_path, ws_copy, model_copy, app->history);
        pthread_mutex_unlock(&app->state_lock);
        char msg[PATH_MAX + 256];
        if (rc == 0) {
            snprintf(msg, sizeof(msg), "Exported session to: %s", out_path);
            tui_add_system_msg(app, msg);
        } else {
            snprintf(msg, sizeof(msg), "Failed to export session to: %s", out_path);
            tui_add_error_msg(app, msg);
        }
        return true;
    }
    if (strcmp(line, "/copy") == 0 || strncmp(line, "/copy ", 6) == 0) {
        const char* mode = (line[5] == ' ') ? (line + 6) : "last";
        while (*mode == ' ') {
            mode++;
        }
        bool copy_code = false;
        if (!mode[0] || strcmp(mode, "last") == 0) {
            copy_code = false;
        } else if (strcmp(mode, "code") == 0) {
            copy_code = true;
        } else {
            tui_add_system_msg(app, "Usage: /copy [last|code]");
            return true;
        }

        char*  last_reply = NULL;
        size_t rlen = 0;
        pthread_mutex_lock(&app->state_lock);
        for (size_t i = app->entry_count; i > 0; i--) {
            if (app->entries[i - 1].kind == ENTRY_ASSISTANT && app->entries[i - 1].text.data &&
                app->entries[i - 1].text.len > 0) {
                last_reply = strdup(app->entries[i - 1].text.data);
                rlen = app->entries[i - 1].text.len;
                break;
            }
        }
        pthread_mutex_unlock(&app->state_lock);

        char*  copied = NULL;
        size_t clen = 0;
        if (last_reply && rlen > 0) {
            if (!copy_code) {
                copied = last_reply;
                last_reply = NULL;
                clen = rlen;
            } else {
                const char* best_start = NULL;
                const char* best_end = NULL;
                const char* p = last_reply;
                const char* endp = last_reply + rlen;
                bool        in_fence = false;
                const char* cur_start = NULL;
                while (p < endp) {
                    const char* nl = (const char*)memchr(p, '\n', (size_t)(endp - p));
                    const char* line_end = nl ? nl : endp;
                    size_t      llen = (size_t)(line_end - p);
                    if (llen >= 3 && p[0] == '`' && p[1] == '`' && p[2] == '`') {
                        if (!in_fence) {
                            in_fence = true;
                            cur_start = nl ? (nl + 1) : endp;
                        } else {
                            in_fence = false;
                            best_start = cur_start;
                            best_end = p;
                        }
                    }
                    p = nl ? (nl + 1) : endp;
                }
                if (best_start && best_end && best_end >= best_start) {
                    clen = (size_t)(best_end - best_start);
                    while (clen > 0 && (best_start[clen - 1] == '\n' || best_start[clen - 1] == '\r')) {
                        clen--;
                    }
                    copied = (char*)malloc(clen + 1);
                    if (copied) {
                        memcpy(copied, best_start, clen);
                        copied[clen] = '\0';
                    }
                }
            }
        }
        free(last_reply);

        if (copied && clen > 0) {
            bool sys_copied = false;
            tui_copy_to_clipboard(copied, clen, &sys_copied);
            char msg[128];
            snprintf(msg,
                     sizeof(msg),
                     "Copied %s (%zu bytes) via OSC52%s.",
                     copy_code ? "last code block" : "last reply",
                     clen,
                     sys_copied ? " + system clipboard" : "");
            tui_add_system_msg(app, msg);
        } else if (copy_code && rlen > 0) {
            tui_add_system_msg(app, "No fenced code block found in last assistant reply.");
        } else {
            tui_add_system_msg(app, "No assistant reply to copy yet.");
        }
        free(copied);
        return true;
    }
    if (strcmp(line, "/init") == 0) {
        if (tui_is_running(app)) {
            tui_add_system_msg(app, "Cannot /init while a task is running.");
            return true;
        }
        char agents_path[PATH_MAX + 32];
        pthread_mutex_lock(&app->state_lock);
        snprintf(agents_path, sizeof(agents_path), "%s/AGENTS.md", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);
        if (access(agents_path, F_OK) == 0) {
            tui_add_system_msg(app, "AGENTS.md already exists in workspace.");
        } else {
            FILE* fp = fopen(agents_path, "wb");
            if (fp) {
                fprintf(fp,
                        "# AGENTS.md\n\n"
                        "## Build & Test\n"
                        "- Describe build and verification commands here.\n\n"
                        "## Conventions\n"
                        "- Keep edits minimal, idiomatic, and verified.\n");
                fclose(fp);
                tui_add_system_msg(app, "Created starter AGENTS.md in workspace.");
                tui_refresh_git_summary(app);
            } else {
                tui_add_error_msg(app, "Failed to create AGENTS.md.");
            }
        }
        return true;
    }
    if (strcmp(line, "/diff") == 0 || strncmp(line, "/diff ", 6) == 0) {
        char* br = NULL;
        char* st = NULL;
        char* df = NULL;
        char  ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);

        if (strncmp(line, "/diff ", 6) == 0 && line[6]) {
            char escaped[PATH_MAX * 2];
            char cmd[PATH_MAX * 2 + 64];
            if (!tui_shell_escape_single_quoted(line + 6, escaped, sizeof(escaped))) {
                tui_add_error_msg(app, "Path too long for /diff.");
                return true;
            }
            snprintf(cmd, sizeof(cmd), "git diff HEAD -- %s", escaped);
            coding_shell_result_t sres;
            coding_shell_run(ws_copy, NULL, cmd, AI_SANDBOX_READ_ONLY, false, 4000, NULL, NULL, NULL, &sres);
            df = sres.stdout_buf ? strdup(sres.stdout_buf) : strdup("");
            br = strdup(line + 6);
            coding_shell_result_free(&sres);
        } else {
            coding_get_git_diff(ws_copy, &br, &st, &df);
        }

        pthread_mutex_lock(&app->state_lock);
        if (st && st[0]) {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", st);
        }
        if (df && df[0]) {
            tui_add_entry_locked(app, ENTRY_DIFF, (br && br[0]) ? br : "git diff", df);
        } else {
            tui_add_entry_locked(app, ENTRY_SYSTEM, "", "Working tree is clean (no diff).");
        }
        app->scroll_offset = 0;
        pthread_mutex_unlock(&app->state_lock);
        free(br);
        free(st);
        free(df);
        return true;
    }
    return false;
}

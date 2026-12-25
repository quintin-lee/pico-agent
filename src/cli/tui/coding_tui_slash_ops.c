#include "cli/tui/coding_tui_slash_ops_priv.h"
#include "cli/config/coding_config.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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
    if (coding_tui_slash_ops_priv_handle_ui(app, line) ||
        coding_tui_slash_ops_priv_handle_session(app, line)) {
        return true;
    }
    return false;
}

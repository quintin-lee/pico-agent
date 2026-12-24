#include "cli/tui/coding_tui_priv.h"
#include "cli/config/coding_config.h"
#include "cli/config/coding_config_priv.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/context/coding_memories.h"
#include "services/ai/coding/worktree/coding_worktree.h"

static void
reload_tui_ws_config(tui_app_t* app, const char* ws_path)
{
    pico_coding_config_t cfg;
    pico_coding_config_load(ws_path, NULL, &cfg);
    coding_context_set_memories_config(cfg.has_memories_enabled ? cfg.memories_enabled : true,
                                       cfg.memories_max_bytes);
    pico_coding_config_apply_otel(&cfg);
    pthread_mutex_lock(&app->state_lock);
    app->enable_memories = cfg.has_memories_enabled ? cfg.memories_enabled : true;
    app->enable_subagents = cfg.has_subagents_enabled ? cfg.subagents_enabled : true;
    pthread_mutex_unlock(&app->state_lock);
}

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool
tui_handle_slash_extra(tui_app_t* app, const char* line)
{
    if (!app || !line) {
        return false;
    }
    if (strcmp(line, "/worktree") == 0 || strncmp(line, "/worktree ", 10) == 0) {
        const char* arg = (strncmp(line, "/worktree ", 10) == 0) ? line + 10 : "list";
        while (*arg == ' ') {
            arg++;
        }
        char ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);

        char err[256] = {0};
        if (strcmp(arg, "list") == 0 || strcmp(arg, "ls") == 0 || strcmp(arg, "status") == 0) {
            coding_worktree_info_t items[32];
            size_t                 cnt = 0;
            if (coding_worktree_list(ws_copy, items, 32, &cnt, err, sizeof(err)) != 0) {
                tui_add_error_msg(app, err[0] ? err : "worktree list failed");
                return true;
            }
            sbuf_t b = {0};
            sb_printf(&b, "Git worktrees (%zu):\n", cnt);
            for (size_t i = 0; i < cnt; i++) {
                sb_printf(&b,
                          "  %s [%s%s] %s (%s)\n",
                          items[i].name,
                          items[i].is_main ? "main" : (items[i].is_managed ? "managed" : "linked"),
                          items[i].is_dirty ? ", dirty" : ", clean",
                          items[i].branch[0] ? items[i].branch : "(detached)",
                          items[i].path);
            }
            tui_add_system_msg(app, b.data ? b.data : "No worktrees.");
            sb_free(&b);
            return true;
        }
        if (strncmp(arg, "create", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ')) {
            const char* name = (arg[6] == ' ') ? arg + 7 : NULL;
            while (name && *name == ' ') name++;
            if (name && !name[0]) name = NULL;
            coding_worktree_info_t info;
            if (coding_worktree_create(ws_copy, name, NULL, &info, err, sizeof(err)) != 0) {
                tui_add_error_msg(app, err[0] ? err : "worktree create failed");
                return true;
            }
            pthread_mutex_lock(&app->state_lock);
            snprintf(app->workspace_root, sizeof(app->workspace_root), "%s", info.path);
            app->is_worktree = true;
            snprintf(app->worktree_base_repo, sizeof(app->worktree_base_repo), "%s", info.base_repo);
            snprintf(app->worktree_name, sizeof(app->worktree_name), "%s", info.name);
            pthread_mutex_unlock(&app->state_lock);
            reload_tui_ws_config(app, info.path);
            char msg[PATH_MAX + 512];
            snprintf(msg, sizeof(msg), "Switched to worktree %.127s (%.191s): %s", info.name, info.branch, info.path);
            tui_add_system_msg(app, msg);
            return true;
        }
        if (strncmp(arg, "switch ", 7) == 0 && arg[7]) {
            coding_worktree_info_t info;
            if (coding_worktree_resolve_target(ws_copy, arg + 7, &info, err, sizeof(err)) != 0) {
                tui_add_error_msg(app, err[0] ? err : "worktree not found");
                return true;
            }
            pthread_mutex_lock(&app->state_lock);
            snprintf(app->workspace_root, sizeof(app->workspace_root), "%s", info.path);
            app->is_worktree = !info.is_main;
            snprintf(app->worktree_base_repo, sizeof(app->worktree_base_repo), "%s", info.is_main ? "" : info.base_repo);
            snprintf(app->worktree_name, sizeof(app->worktree_name), "%s", info.is_main ? "" : info.name);
            pthread_mutex_unlock(&app->state_lock);
            reload_tui_ws_config(app, info.path);
            char msg[PATH_MAX + 256];
            snprintf(msg, sizeof(msg), "Switched workspace to %.127s (%s)", info.name, info.path);
            tui_add_system_msg(app, msg);
            return true;
        }
        if (strncmp(arg, "diff ", 5) == 0 && arg[5]) {
            char* diff = NULL;
            char* stat = NULL;
            if (coding_worktree_diff(ws_copy, arg + 5, &diff, &stat, err, sizeof(err)) != 0) {
                tui_add_error_msg(app, err[0] ? err : "worktree diff failed");
                return true;
            }
            pthread_mutex_lock(&app->state_lock);
            if (stat && stat[0]) tui_add_entry_locked(app, ENTRY_SYSTEM, "", stat);
            if (diff && diff[0]) tui_add_entry_locked(app, ENTRY_DIFF, arg + 5, diff);
            else tui_add_entry_locked(app, ENTRY_SYSTEM, "", "No tracked changes in worktree.");
            app->scroll_offset = 0;
            pthread_mutex_unlock(&app->state_lock);
            free(diff);
            free(stat);
            return true;
        }
        if (strncmp(arg, "apply ", 6) == 0 && arg[6]) {
            if (coding_worktree_apply(ws_copy, arg + 6, false, err, sizeof(err)) != 0) {
                tui_add_error_msg(app, err[0] ? err : "worktree apply failed");
                return true;
            }
            tui_add_system_msg(app, "Applied worktree changes to main repo.");
            return true;
        }
        if (strncmp(arg, "merge ", 6) == 0 && arg[6]) {
            if (coding_worktree_merge(ws_copy, arg + 6, false, NULL, false, err, sizeof(err)) != 0) {
                tui_add_error_msg(app, err[0] ? err : "worktree merge failed");
                return true;
            }
            tui_add_system_msg(app, "Merged worktree branch into main repo.");
            return true;
        }
        if (strcmp(arg, "clean") == 0) {
            size_t removed = 0;
            if (coding_worktree_clean(ws_copy, false, &removed, err, sizeof(err)) != 0) {
                tui_add_error_msg(app, err[0] ? err : "worktree clean failed");
                return true;
            }
            char msg[128];
            snprintf(msg, sizeof(msg), "Cleaned %zu clean managed worktree(s).", removed);
            tui_add_system_msg(app, msg);
            return true;
        }
        tui_add_system_msg(app, "Usage: /worktree [list|create [name]|switch <name>|diff <name>|apply <name>|merge <name>|clean]");
        return true;
    }

    if (strcmp(line, "/memories") == 0 || strncmp(line, "/memories ", 10) == 0) {
        const char* arg = (strncmp(line, "/memories ", 10) == 0) ? line + 10 : "list";
        while (*arg == ' ') {
            arg++;
        }
        char ws_copy[PATH_MAX];
        pthread_mutex_lock(&app->state_lock);
        snprintf(ws_copy, sizeof(ws_copy), "%s", app->workspace_root);
        pthread_mutex_unlock(&app->state_lock);

        char err[256] = {0};
        if (strcmp(arg, "list") == 0 || strcmp(arg, "ls") == 0) {
            coding_memory_entry_t items[CODING_MEMORY_MAX_ENTRIES];
            size_t                cnt = 0;
            coding_memories_list(ws_copy, true, items, CODING_MEMORY_MAX_ENTRIES, &cnt);
            if (cnt == 0) {
                tui_add_system_msg(app, "No local memories saved. Use /memories add <text>.");
                return true;
            }
            sbuf_t b = {0};
            sb_printf(&b, "Local memories (%zu):\n", cnt);
            for (size_t i = 0; i < cnt; i++) {
                sb_printf(&b,
                          "  %s%s [%s/%s] %s\n",
                          items[i].id,
                          items[i].pinned ? "*" : "",
                          items[i].scope,
                          items[i].category,
                          items[i].content);
            }
            tui_add_system_msg(app, b.data ? b.data : "");
            sb_free(&b);
            return true;
        }
        if (strncmp(arg, "add ", 4) == 0 && arg[4]) {
            const char* scope = "workspace";
            const char* text = arg + 4;
            if (strncmp(text, "--global ", 9) == 0) {
                scope = "global";
                text += 9;
            }
            char id[32] = {0};
            if (coding_memories_save(ws_copy, scope, "general", text, false, id, sizeof(id), err, sizeof(err)) != 0) {
                tui_add_error_msg(app, err[0] ? err : "failed to save memory");
                return true;
            }
            char msg[128];
            snprintf(msg, sizeof(msg), "Saved %s memory %s", scope, id);
            tui_add_system_msg(app, msg);
            return true;
        }
        if (strncmp(arg, "forget ", 7) == 0 && arg[7]) {
            if (coding_memories_delete(arg + 7, err, sizeof(err)) != 0) {
                tui_add_error_msg(app, err[0] ? err : "memory id not found");
                return true;
            }
            tui_add_system_msg(app, "Deleted memory entry.");
            return true;
        }
        if (strcmp(arg, "clear") == 0) {
            size_t removed = 0;
            if (coding_memories_clear(ws_copy, false, &removed, err, sizeof(err)) != 0) {
                tui_add_error_msg(app, err[0] ? err : "failed to clear memories");
                return true;
            }
            char msg[128];
            snprintf(msg, sizeof(msg), "Cleared %zu workspace memory entry(ies).", removed);
            tui_add_system_msg(app, msg);
            return true;
        }
        tui_add_system_msg(app, "Usage: /memories [list|add [--global] <text>|forget <id>|clear]");
        return true;
    }

    return false;
}

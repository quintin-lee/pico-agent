#include "services/ai/coding/subagent/coding_subagent_priv.h"

#include "cli/config/coding_config.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char* k_subagent_fast_discipline =
    "\n\n[SUBAGENT DISCIPLINE]\n"
    "Return concise, factual text-only findings with `file:line` references; no preamble, task restatement, empty sections, or raw log dumps.\n";

int
coding_subagent_spawn(const coding_subagent_spawn_opts_t* opts,
                      coding_subagent_info_t*             out_info,
                      char**                              out_summary,
                      char*                               err_buf,
                      size_t                              err_cap)
{
    if (out_summary) {
        *out_summary = NULL;
    }
    if (!opts || !opts->task || !opts->task[0]) {
        coding_sa_set_err(err_buf, err_cap, "task is required");
        return -1;
    }

    int cur_max_conc = CODING_SUBAGENT_DEFAULT_MAX_CONCURRENT;
    int cur_max_depth = CODING_SUBAGENT_DEFAULT_MAX_DEPTH;
    int cur_def_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;
    coding_subagent_get_limits(&cur_max_conc, &cur_max_depth, &cur_def_turns);

    int eff_max_depth =
        (opts->max_depth_override > 0) ? opts->max_depth_override : cur_max_depth;
    if (eff_max_depth < 1) {
        eff_max_depth = 1;
    }
    if (eff_max_depth > 3) {
        eff_max_depth = 3;
    }
    if (opts->parent_depth >= eff_max_depth) {
        char msg[128];
        snprintf(msg,
                 sizeof(msg),
                 "subagent_depth_limit: nested subagent calls are disabled (max depth %d)",
                 eff_max_depth);
        coding_sa_set_err(err_buf, err_cap, msg);
        return -1;
    }

    bool        role_omitted = (!opts->role || !opts->role[0]);
    bool        role_auto = (!role_omitted && strcasecmp(opts->role, "auto") == 0);
    char        inferred_role[64] = {0};
    bool        auto_routed = false;
    const char* req_role = role_omitted ? "default" : opts->role;
    if (role_auto || (role_omitted && coding_subagent_get_auto_mode() != CODING_SUBAGENT_AUTO_OFF)) {
        if (coding_subagent_infer_role(opts->workspace_root,
                                       opts->task,
                                       opts->parent_sandbox,
                                       opts->parent_approval,
                                       inferred_role,
                                       sizeof(inferred_role))) {
            req_role = inferred_role;
            auto_routed = true;
        } else if (role_auto) {
            req_role = "default";
        }
    }
    coding_subagent_def_t def;
    bool                  found_def =
        coding_subagent_find_def(opts->workspace_root, req_role, &def);
    if (!found_def) {
        coding_subagent_find_def(opts->workspace_root, "default", &def);
    }

    char eff_ws[PATH_MAX] = {0};
    if (opts->workspace_root && opts->workspace_root[0]) {
        if (!coding_sa_resolve_subagent_cwd(opts->workspace_root, opts->cwd, eff_ws, sizeof(eff_ws))) {
            coding_sa_set_err(err_buf,
                    err_cap,
                    "invalid cwd: must be an existing directory inside workspace_root");
            return -1;
        }
    }

    bool ws_restricted =
        (opts->workspace_root && opts->workspace_root[0])
            ? pico_coding_config_is_workspace_restricted(opts->workspace_root)
            : false;

    bool              wants_write = false;
    ai_sandbox_mode_t sub_sb = AI_SANDBOX_READ_ONLY;
    bool              downgraded = false;

    if (opts->mode && opts->mode[0]) {
        wants_write = (strcasecmp(opts->mode, "workspace-write") == 0);
    } else if (strcasecmp(req_role, "explorer") == 0 || strcasecmp(req_role, "reviewer") == 0) {
        wants_write = false;
    } else if (found_def && def.has_mode) {
        wants_write = (def.mode == AI_SANDBOX_WORKSPACE_WRITE ||
                       def.mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    } else if (strcasecmp(req_role, "worker") == 0) {
        wants_write = true;
    }

    if (wants_write) {
        if (found_def && strcmp(def.source, "workspace") == 0 && ws_restricted) {
            downgraded = true;
        } else if (opts->parent_sandbox != AI_SANDBOX_READ_ONLY &&
                   opts->parent_approval == AI_APPROVAL_NEVER) {
            sub_sb = AI_SANDBOX_WORKSPACE_WRITE;
        } else {
            downgraded = true;
        }
    }

    int max_turns = opts->max_turns;
    if (max_turns <= 0) {
        max_turns = (found_def && def.max_turns > 0) ? def.max_turns : cur_def_turns;
    }
    if (max_turns < 1) {
        max_turns = 1;
    }
    if (max_turns > 30) {
        max_turns = 30;
    }

    const char* eff_model = NULL;
    if (opts->model_name && opts->model_name[0]) {
        eff_model = opts->model_name;
    } else if (found_def && def.model[0]) {
        eff_model = def.model;
    } else if (opts->parent_model_name && opts->parent_model_name[0]) {
        eff_model = opts->parent_model_name;
    }

    const char* eff_effort = NULL;
    if (opts->reasoning_effort && opts->reasoning_effort[0] &&
        strcmp(opts->reasoning_effort, "auto") != 0) {
        eff_effort = opts->reasoning_effort;
    } else if (found_def && def.reasoning_effort[0] &&
               strcmp(def.reasoning_effort, "auto") != 0) {
        eff_effort = def.reasoning_effort;
    }

    /* Allocate slot under lock, enforcing max_concurrent */
    int      evict_idx = -1;
    unsigned evict_gen = 0;
    int      slot_idx = -1;
    unsigned gen = 0;
    coding_subagent_info_t spawned_info;

    /* Create worktree outside g_coding_sa_lock to avoid blocking concurrent subagent ops on git. */
    char pre_wt_dir[PATH_MAX] = {0};
    bool has_pre_wt = false;
    if (opts->use_worktree && sub_sb != AI_SANDBOX_READ_ONLY && opts->workspace_root &&
        opts->workspace_root[0]) {
        has_pre_wt = coding_sa_create_worktree(opts->workspace_root, pre_wt_dir, sizeof(pre_wt_dir));
    }

    pthread_mutex_lock(&g_coding_sa_lock);
    for (;;) {
        int running_count = 0;
        for (int i = 0; i < CODING_SUBAGENT_MAX_SLOTS; i++) {
            if (g_coding_sa_slots[i].used && g_coding_sa_slots[i].status == CODING_SUBAGENT_RUNNING) {
                running_count++;
            }
        }
        if (running_count >= cur_max_conc) {
            pthread_mutex_unlock(&g_coding_sa_lock);
            if (has_pre_wt) coding_sa_remove_worktree(opts->workspace_root, pre_wt_dir);
            char msg[128];
            snprintf(msg,
                     sizeof(msg),
                     "subagent_concurrency_limit: %d/%d subagents currently running",
                     running_count,
                     cur_max_conc);
            coding_sa_set_err(err_buf, err_cap, msg);
            return -1;
        }
        evict_idx = -1;
        evict_gen = 0;
        slot_idx = coding_sa_alloc_slot_locked(&evict_idx, &evict_gen);
        if (slot_idx < 0) {
            pthread_mutex_unlock(&g_coding_sa_lock);
            if (has_pre_wt) coding_sa_remove_worktree(opts->workspace_root, pre_wt_dir);
            coding_sa_set_err(err_buf, err_cap, "subagent_concurrency_limit: all slots occupied");
            return -1;
        }
        if (evict_idx >= 0) {
            pthread_t th = g_coding_sa_slots[evict_idx].thread;
            g_coding_sa_slots[evict_idx].has_thread = false;
            pthread_mutex_unlock(&g_coding_sa_lock);
            pthread_join(th, NULL);
            pthread_mutex_lock(&g_coding_sa_lock);
            /* Re-validate slot wasn't claimed while unlocked */
            if (g_coding_sa_slots[slot_idx].used &&
                (g_coding_sa_slots[slot_idx].generation != evict_gen ||
                 g_coding_sa_slots[slot_idx].status == CODING_SUBAGENT_RUNNING)) {
                continue;
            }
        }
        break;
    }

    char evict_rm_base[PATH_MAX] = {0};
    char evict_rm_wt[PATH_MAX] = {0};
    subagent_slot_t* s = &g_coding_sa_slots[slot_idx];
    if (s->used) {
        coding_sa_slot_free_contents_locked(s,
                                            evict_rm_base,
                                            sizeof(evict_rm_base),
                                            evict_rm_wt,
                                            sizeof(evict_rm_wt));
    }
    s->used = true;
    s->generation = g_coding_sa_next_gen++;
    gen = s->generation;
    atomic_init(&s->cancel_flag, false);
    s->cancel_requested = false;
    snprintf(s->agent_id, sizeof(s->agent_id), "sa_%u", g_coding_sa_next_seq++);
    snprintf(s->role, sizeof(s->role), "%s", found_def ? def.name : req_role);
    snprintf(s->nickname,
             sizeof(s->nickname),
             "%s",
             (opts->nickname && opts->nickname[0]) ? opts->nickname : "");
    snprintf(s->parent_agent_id,
             sizeof(s->parent_agent_id),
             "%s",
             opts->parent_agent_id ? opts->parent_agent_id : "");
    coding_sa_make_task_preview(opts->task, s->task_preview, sizeof(s->task_preview));
    snprintf(s->workspace_root, sizeof(s->workspace_root), "%s", eff_ws);
    snprintf(s->base_workspace_root,
             sizeof(s->base_workspace_root),
             "%s",
             opts->workspace_root ? opts->workspace_root : "");
    if (has_pre_wt) {
        s->is_worktree = true;
        snprintf(s->worktree_path, sizeof(s->worktree_path), "%s", pre_wt_dir);
        snprintf(s->workspace_root, sizeof(s->workspace_root), "%s", pre_wt_dir);
    }
    for (size_t i = 0;
         i < opts->extra_writable_dir_count && i < AI_MAX_EXTRA_WRITABLE_DIRS;
         i++) {
        if (opts->extra_writable_dirs && opts->extra_writable_dirs[i] &&
            opts->extra_writable_dirs[i][0]) {
            char* dup = strdup(opts->extra_writable_dirs[i]);
            if (dup) {
                s->extra_writable_dirs[s->extra_writable_dir_count++] = dup;
            }
        }
    }
    s->sandbox_mode = sub_sb;
    s->approval_policy = AI_APPROVAL_NEVER;
    s->execution_policy = opts->execution_policy;
    snprintf(s->provider_id,
             sizeof(s->provider_id),
             "%s",
             opts->provider_id ? opts->provider_id : "");
    snprintf(s->model_name, sizeof(s->model_name), "%s", eff_model ? eff_model : "");
    snprintf(s->reasoning_effort,
             sizeof(s->reasoning_effort),
             "%s",
             eff_effort ? eff_effort : "");
    if (opts->tools_override && opts->tools_override[0]) {
        snprintf(s->allowed_tools, sizeof(s->allowed_tools), "%s", opts->tools_override);
    } else if (found_def && def.tools[0]) {
        snprintf(s->allowed_tools, sizeof(s->allowed_tools), "%s", def.tools);
    }
    if (found_def && def.disallowed_tools[0]) {
        snprintf(s->disallowed_tools, sizeof(s->disallowed_tools), "%s", def.disallowed_tools);
    }
    const char* base_sp = def.system_prompt[0]
                              ? def.system_prompt
                              : "Focused delegated sub-task (return a concise, factual report with concrete file paths and line numbers):";
    size_t disc_len = strlen(k_subagent_fast_discipline);
    size_t max_base = (sizeof(s->system_prompt) > disc_len + 1)
                          ? (sizeof(s->system_prompt) - disc_len - 1)
                          : 0;
    size_t base_len = strlen(base_sp);
    if (base_len > max_base) {
        base_len = max_base;
    }
    memcpy(s->system_prompt, base_sp, base_len);
    memcpy(s->system_prompt + base_len, k_subagent_fast_discipline, disc_len);
    s->system_prompt[base_len + disc_len] = '\0';
    s->enable_web_search = opts->enable_web_search;
    s->downgraded = downgraded;
    s->auto_routed_role = auto_routed;
    s->user_id = opts->user_id;
    s->depth = opts->parent_depth + 1;
    s->max_depth = eff_max_depth;
    s->max_turns = max_turns;
    s->status = CODING_SUBAGENT_RUNNING;
    s->started_at = coding_sa_now_unix();
    s->updated_at = s->started_at;

    s->history = csilk_json_array();
    if (s->system_prompt[0]) {
        csilk_json_t* smsg = csilk_json_object();
        csilk_json_add_string(smsg, "role", "system");
        csilk_json_add_string(smsg, "content", s->system_prompt);
        csilk_json_array_append(s->history, smsg);
    }
    if (opts->fork_context && opts->parent_messages && csilk_json_is_array(opts->parent_messages)) {
        size_t total = csilk_json_array_size(opts->parent_messages);
        size_t start = (total > SA_MAX_FORK_MSGS) ? (total - SA_MAX_FORK_MSGS) : 0;
        for (size_t i = start; i < total; i++) {
            const csilk_json_t* m = csilk_json_array_get(opts->parent_messages, i);
            if (!m || !csilk_json_is_object(m)) {
                continue;
            }
            const char* role = csilk_json_get_string(m, "role");
            const char* content = csilk_json_get_string(m, "content");
            if (!role || !content || !content[0]) {
                continue;
            }
            if (strcmp(role, "user") != 0 && strcmp(role, "assistant") != 0) {
                continue;
            }
            csilk_json_t* copy_m = csilk_json_object();
            csilk_json_add_string(copy_m, "role", role);
            csilk_json_add_string(copy_m, "content", content);
            csilk_json_array_append(s->history, copy_m);
        }
    }

    csilk_json_t* umsg = csilk_json_object();
    csilk_json_add_string(umsg, "role", "user");
    csilk_json_add_string(umsg, "content", opts->task);
    csilk_json_array_append(s->history, umsg);

    coding_sa_slot_snapshot_info_locked(s, &spawned_info);
    pthread_mutex_unlock(&g_coding_sa_lock);
    if (evict_rm_wt[0]) {
        coding_sa_remove_worktree(evict_rm_base, evict_rm_wt);
    }

    coding_sa_emit_event("spawned", &spawned_info, spawned_info.task_preview);

    if (!opts->background) {
        if (opts->sync_cancel_token) {
            subagent_sync_thread_arg_t sarg = {
                .slot_idx = slot_idx,
                .gen = gen,
                .sync_cancel_token = opts->sync_cancel_token,
                .sync_tool_call_id = opts->sync_tool_call_id,
                .sync_on_output_chunk = opts->sync_on_output_chunk,
                .sync_on_file_diff = opts->sync_on_file_diff,
                .sync_cb_udata = opts->sync_cb_udata,
                .done = false,
            };
            pthread_t sync_thr;
            if (pthread_create(&sync_thr, NULL, coding_sa_sync_worker_thread, &sarg) == 0) {
                bool cancel_propagated = false;
                pthread_mutex_lock(&g_coding_sa_lock);
                while (!sarg.done) {
                    if (!cancel_propagated && *opts->sync_cancel_token) {
                        cancel_propagated = true;
                        if (g_coding_sa_slots[slot_idx].used && g_coding_sa_slots[slot_idx].generation == gen) {
                            atomic_store(&g_coding_sa_slots[slot_idx].cancel_flag, true);
                            g_coding_sa_slots[slot_idx].cancel_requested = true;
                        }
                        pthread_cond_broadcast(&g_coding_sa_cond);
                    }
                    struct timespec slice;
                    coding_sa_make_wait_slice(&slice, NULL, 25L);
                    (void)pthread_cond_timedwait(&g_coding_sa_cond, &g_coding_sa_lock, &slice);
                }
                pthread_mutex_unlock(&g_coding_sa_lock);
                pthread_join(sync_thr, NULL);
            } else {
                coding_sa_run_turn(slot_idx,
                                  gen,
                                  true,
                                  opts->sync_cancel_token,
                                  opts->sync_tool_call_id,
                                  opts->sync_on_output_chunk,
                                  opts->sync_on_file_diff,
                                  opts->sync_cb_udata);
            }
        } else {
            coding_sa_run_turn(slot_idx,
                              gen,
                              true,
                              opts->sync_cancel_token,
                              opts->sync_tool_call_id,
                              opts->sync_on_output_chunk,
                              opts->sync_on_file_diff,
                              opts->sync_cb_udata);
        }
        pthread_mutex_lock(&g_coding_sa_lock);
        s = &g_coding_sa_slots[slot_idx];
        if (s->used && s->generation == gen) {
            if (out_info) {
                coding_sa_slot_snapshot_info_locked(s, out_info);
            }
            if (out_summary) {
                *out_summary = strdup(s->last_summary ? s->last_summary : "");
            }
            if (s->status != CODING_SUBAGENT_COMPLETED && err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s", s->error[0] ? s->error : "subagent failed");
            }
        }
        pthread_mutex_unlock(&g_coding_sa_lock);
        return 0;
    }

    subagent_thread_arg_t* targ = (subagent_thread_arg_t*)calloc(1, sizeof(*targ));
    if (!targ) {
        char err_rm_base[PATH_MAX] = {0};
        char err_rm_wt[PATH_MAX] = {0};
        pthread_mutex_lock(&g_coding_sa_lock);
        if (g_coding_sa_slots[slot_idx].used && g_coding_sa_slots[slot_idx].generation == gen) {
            coding_sa_slot_free_contents_locked(&g_coding_sa_slots[slot_idx],
                                                err_rm_base,
                                                sizeof(err_rm_base),
                                                err_rm_wt,
                                                sizeof(err_rm_wt));
        }
        pthread_mutex_unlock(&g_coding_sa_lock);
        if (err_rm_wt[0]) {
            coding_sa_remove_worktree(err_rm_base, err_rm_wt);
        }
        coding_sa_set_err(err_buf, err_cap, "out of memory");
        return -1;
    }
    targ->slot_idx = slot_idx;
    targ->generation = gen;

    pthread_t th;
    pthread_mutex_lock(&g_coding_sa_lock);
    if (!g_coding_sa_slots[slot_idx].used || g_coding_sa_slots[slot_idx].generation != gen ||
        g_coding_sa_slots[slot_idx].closing) {
        pthread_mutex_unlock(&g_coding_sa_lock);
        free(targ);
        coding_sa_set_err(err_buf, err_cap, "subagent slot closed during startup");
        return -1;
    }
    if (pthread_create(&th, NULL, coding_sa_worker_thread, targ) != 0) {
        char err_rm_base[PATH_MAX] = {0};
        char err_rm_wt[PATH_MAX] = {0};
        coding_sa_slot_free_contents_locked(&g_coding_sa_slots[slot_idx],
                                            err_rm_base,
                                            sizeof(err_rm_base),
                                            err_rm_wt,
                                            sizeof(err_rm_wt));
        pthread_mutex_unlock(&g_coding_sa_lock);
        if (err_rm_wt[0]) {
            coding_sa_remove_worktree(err_rm_base, err_rm_wt);
        }
        free(targ);
        coding_sa_set_err(err_buf, err_cap, "failed to create subagent worker thread");
        return -1;
    }
    g_coding_sa_slots[slot_idx].thread = th;
    g_coding_sa_slots[slot_idx].has_thread = true;
    if (out_info) {
        coding_sa_slot_snapshot_info_locked(&g_coding_sa_slots[slot_idx], out_info);
    }
    pthread_mutex_unlock(&g_coding_sa_lock);
    return 0;
}

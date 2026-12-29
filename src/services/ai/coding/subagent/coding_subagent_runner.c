#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/subagent/coding_subagent_priv.h"
#include "services/ai/coding/subagent/coding_subagent_runner_priv.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* Core Turn Execution (shared by sync and async workers)                     */
/* -------------------------------------------------------------------------- */

void
coding_sa_run_turn(int                  slot_idx,
                  unsigned             gen,
                  bool                 is_sync,
                  const volatile bool* sync_cancel_token,
                  const char*          sync_tool_call_id,
                  void (*sync_on_output_chunk)(const char*, const char*, const char*, void*),
                  void (*sync_on_file_diff)(const char*, const char*, const char*, void*),
                  void* sync_cb_udata)
{
    ai_runtime_context_t   sub;
    coding_subagent_info_t start_info;
    bool                   valid = false;
    volatile bool*         cancel_ptr = NULL;

    ai_runtime_context_init(&sub);

    pthread_mutex_lock(&g_coding_sa_lock);
    subagent_slot_t* s = &g_coding_sa_slots[slot_idx];
    if (s->used && s->generation == gen && !s->closing) {
        valid = true;
        s->active_exec_count++;
        sub.user_id = s->user_id;
        sub.enable_coding_tools = true;
        sub.enable_web_search = s->enable_web_search;
        sub.subagent_depth = s->depth;
        sub.subagent_max_depth = s->max_depth;
        snprintf(sub.subagent_id, sizeof(sub.subagent_id), "%s", s->agent_id);
        snprintf(sub.workspace_root, sizeof(sub.workspace_root), "%s", s->workspace_root);
        for (size_t i = 0;
             i < s->extra_writable_dir_count && i < AI_MAX_EXTRA_WRITABLE_DIRS;
             i++) {
            if (s->extra_writable_dirs[i] && s->extra_writable_dirs[i][0]) {
                snprintf(sub.extra_writable_dirs[sub.extra_writable_dir_count++],
                         sizeof(sub.extra_writable_dirs[0]),
                         "%s",
                         s->extra_writable_dirs[i]);
            }
        }
        sub.sandbox_mode = s->sandbox_mode;
        sub.approval_policy = AI_APPROVAL_NEVER;
        sub.turn_execution_policy = s->execution_policy;
        sub.execution_policy_explicit = true;
        sub.disable_stream = true;
        sub.limits.max_iterations = s->max_turns;
        sub.limits.tool_budget = s->max_turns * 4;
        if (s->provider_id[0]) {
            snprintf(sub.provider_id, sizeof(sub.provider_id), "%s", s->provider_id);
        }
        if (s->model_name[0]) {
            snprintf(sub.model_name, sizeof(sub.model_name), "%s", s->model_name);
        }
        if (s->reasoning_effort[0] && strcmp(s->reasoning_effort, "auto") != 0) {
            snprintf(sub.reasoning_effort, sizeof(sub.reasoning_effort), "%s", s->reasoning_effort);
        }
        snprintf(sub.allowed_tools, sizeof(sub.allowed_tools), "%s", s->allowed_tools);
        snprintf(sub.disallowed_tools, sizeof(sub.disallowed_tools), "%s", s->disallowed_tools);
        if (s->history) {
            csilk_json_free(sub.messages);
            sub.messages = csilk_json_copy(s->history);
        }
        /* Bind cancel_token to slot's persistent volatile bool flag (no atomic_bool cast). */
        cancel_ptr = &s->cancel_requested;
        sub.cancel_token = cancel_ptr;

        char tline[128];
        snprintf(tline, sizeof(tline), "[turn %d started] role=%s mode=%s",
                 s->turns_completed + 1,
                 s->role,
                 ai_sandbox_mode_to_string(s->sandbox_mode));
        coding_sa_slot_append_log_locked(s, tline);
        coding_sa_slot_snapshot_info_locked(s, &start_info);
    }
    pthread_mutex_unlock(&g_coding_sa_lock);

    if (!valid) {
        ai_runtime_context_free(&sub);
        return;
    }

    if (is_sync && sync_cancel_token && *sync_cancel_token) {
        pthread_mutex_lock(&g_coding_sa_lock);
        if (g_coding_sa_slots[slot_idx].used && g_coding_sa_slots[slot_idx].generation == gen) {
            atomic_store(&g_coding_sa_slots[slot_idx].cancel_flag, true);
            g_coding_sa_slots[slot_idx].cancel_requested = true;
        }
        pthread_mutex_unlock(&g_coding_sa_lock);
    }

    char* sa_hook_ctx = NULL;
    char  sa_hook_block[512] = {0};
    if (!coding_hooks_run_subagent_start(sub.workspace_root,
                                         start_info.agent_id,
                                         start_info.role,
                                         start_info.task_preview,
                                         &sa_hook_ctx,
                                         sa_hook_block,
                                         sizeof(sa_hook_block))) {
        free(sa_hook_ctx);
        coding_subagent_info_t blk_info;
        bool                   emit_blk = false;
        pthread_mutex_lock(&g_coding_sa_lock);
        s = &g_coding_sa_slots[slot_idx];
        if (s->used && s->generation == gen) {
            s->status = CODING_SUBAGENT_FAILED;
            snprintf(s->error,
                     sizeof(s->error),
                     "%s",
                     sa_hook_block[0] ? sa_hook_block : "Blocked by SubagentStart hook");
            s->updated_at = coding_sa_now_unix();
            s->finished_at = s->updated_at;
            if (!is_sync) {
                s->thread_exited = true;
            }
            if (s->active_exec_count > 0) {
                s->active_exec_count--;
            }
            coding_sa_slot_snapshot_info_locked(s, &blk_info);
            emit_blk = true;
            pthread_cond_broadcast(&g_coding_sa_cond);
        }
        pthread_mutex_unlock(&g_coding_sa_lock);
        if (emit_blk) {
            coding_hooks_run_subagent_stop(sub.workspace_root,
                                           blk_info.agent_id,
                                           blk_info.role,
                                           "failed",
                                           blk_info.turns_completed,
                                           blk_info.total_tokens,
                                           blk_info.error);
            coding_sa_emit_event("failed", &blk_info, blk_info.error);
        }
        ai_runtime_context_free(&sub);
        return;
    }
    if (sa_hook_ctx && sa_hook_ctx[0]) {
        if (!sub.messages) {
            sub.messages = csilk_json_array();
        }
        size_t nmsg = csilk_json_array_size(sub.messages);
        bool   injected = false;
        for (size_t mi = nmsg; mi > 0; mi--) {
            csilk_json_t* m = (csilk_json_t*)csilk_json_array_get(sub.messages, mi - 1);
            const char*   role = m ? csilk_json_get_string(m, "role") : NULL;
            const char*   cnt = m ? csilk_json_get_string(m, "content") : NULL;
            if (role && strcmp(role, "user") == 0 && cnt) {
                size_t nlen = strlen(sa_hook_ctx) + strlen(cnt) + 48;
                char*  merged = (char*)malloc(nlen);
                if (merged) {
                    snprintf(merged, nlen, "[SubagentStart hook context]\n%s\n\n%s", sa_hook_ctx, cnt);
                    csilk_json_replace_object(m, "content", csilk_json_string_new(merged));
                    free(merged);
                    injected = true;
                }
                break;
            }
        }
        if (!injected) {
            csilk_json_t* hm = csilk_json_object();
            csilk_json_add_string(hm, "role", "user");
            csilk_json_add_string(hm, "content", sa_hook_ctx);
            csilk_json_array_append(sub.messages, hm);
        }
    }
    free(sa_hook_ctx);

    coding_sa_emit_event("started", &start_info, start_info.role);

    subagent_cb_ctx_t cb_ctx = {
        .slot_idx = slot_idx,
        .generation = gen,
        .is_sync = is_sync,
        .sync_cancel_token = sync_cancel_token,
        .sync_tool_call_id = sync_tool_call_id,
        .sync_on_output_chunk = sync_on_output_chunk,
        .sync_on_file_diff = sync_on_file_diff,
        .sync_cb_udata = sync_cb_udata,
    };
    ai_runtime_callbacks_t cbs = {
        .on_tool_call = coding_subagent_runner_priv_on_tool_call,
        .on_tool_result = coding_subagent_runner_priv_on_tool_result,
        .on_file_diff = coding_subagent_runner_priv_on_file_diff,
        .on_steer_poll = coding_subagent_runner_priv_on_steer_poll,
    };

    ai_runtime_result_t res = ai_runtime_execute_with_callbacks(NULL, &sub, &cbs, &cb_ctx, NULL);

    coding_subagent_info_t end_info = {0};
    bool                   emit_end = false;
    const char*            end_ev = "completed";
    char                   wt_path_copy[PATH_MAX] = {0};
    char                   wt_diff_copy[512] = {0};
    bool                   collect_wt = false;

    pthread_mutex_lock(&g_coding_sa_lock);
    if (g_coding_sa_slots[slot_idx].used && g_coding_sa_slots[slot_idx].generation == gen &&
        g_coding_sa_slots[slot_idx].is_worktree && g_coding_sa_slots[slot_idx].worktree_path[0]) {
        collect_wt = true;
        snprintf(wt_path_copy, sizeof(wt_path_copy), "%s", g_coding_sa_slots[slot_idx].worktree_path);
    }
    pthread_mutex_unlock(&g_coding_sa_lock);
    if (collect_wt) {
        coding_subagent_runner_priv_collect_worktree_diff(
            wt_path_copy, wt_diff_copy, sizeof(wt_diff_copy));
    }

    pthread_mutex_lock(&g_coding_sa_lock);
    s = &g_coding_sa_slots[slot_idx];
    if (s->used && s->generation == gen) {
        if (collect_wt) {
            snprintf(s->worktree_diff_stat, sizeof(s->worktree_diff_stat), "%s", wt_diff_copy);
        }
        bool was_cancelled =
            atomic_load(&s->cancel_flag) ||
            (is_sync && sync_cancel_token && *sync_cancel_token) ||
            (res.status.code == AI_RUNTIME_ERR_CANCELLED);
        s->current_tool[0] = '\0';
        s->turns_completed += 1;
        s->iterations_done += res.stats.iterations_done;
        s->tool_calls_count += res.stats.tool_calls_count;
        s->prompt_tokens += res.stats.prompt_tokens;
        s->completion_tokens += res.stats.completion_tokens;
        s->total_tokens += res.stats.total_tokens;
        s->total_cost += res.stats.total_cost;
        s->updated_at = coding_sa_now_unix();
        s->finished_at = s->updated_at;

        if (was_cancelled) {
            s->status = CODING_SUBAGENT_CANCELLED;
            snprintf(s->error, sizeof(s->error), "cancelled");
            end_ev = "cancelled";
        } else if (res.status.code == AI_RUNTIME_ERR_OK) {
            s->status = CODING_SUBAGENT_COMPLETED;
            s->error[0] = '\0';
            end_ev = "completed";
        } else {
            s->status = CODING_SUBAGENT_FAILED;
            const char* emsg =
                res.status.detail[0]
                    ? res.status.detail
                    : (res.status.message[0] ? res.status.message : "subagent failed");
            snprintf(s->error, sizeof(s->error), "%.255s", emsg);
            end_ev = "failed";
        }

        if (res.final_content && res.final_content[0]) {
            free(s->last_summary);
            s->last_summary = strdup(res.final_content);
            if (s->history && res.status.code == AI_RUNTIME_ERR_OK) {
                csilk_json_t* amsg = csilk_json_object();
                csilk_json_add_string(amsg, "role", "assistant");
                csilk_json_add_string(amsg, "content", res.final_content);
                csilk_json_array_append(s->history, amsg);
            }
        } else if (res.status.code == AI_RUNTIME_ERR_OK) {
            free(s->last_summary);
            s->last_summary = strdup("");
        }

        char lbuf[320];
        if (s->status == CODING_SUBAGENT_COMPLETED) {
            snprintf(lbuf,
                     sizeof(lbuf),
                     "[turn %d completed] iters=%d tools=%d tokens=%d",
                     s->turns_completed,
                     res.stats.iterations_done,
                     res.stats.tool_calls_count,
                     res.stats.total_tokens);
        } else {
            snprintf(lbuf,
                     sizeof(lbuf),
                     "[turn %d %s] %.200s",
                     s->turns_completed,
                     coding_subagent_status_to_string(s->status),
                     s->error);
        }
        coding_sa_slot_append_log_locked(s, lbuf);
        if (!is_sync) {
            s->thread_exited = true;
        }
        if (s->active_exec_count > 0) {
            s->active_exec_count--;
        }
        coding_sa_slot_snapshot_info_locked(s, &end_info);
        emit_end = true;
        pthread_cond_broadcast(&g_coding_sa_cond);
    }
    pthread_mutex_unlock(&g_coding_sa_lock);

    char sub_ws_copy[PATH_MAX];
    snprintf(sub_ws_copy, sizeof(sub_ws_copy), "%s", sub.workspace_root);
    if (emit_end) {
        char sa_summary[512];
        snprintf(sa_summary,
                 sizeof(sa_summary),
                 "%s",
                 end_info.error[0]
                     ? end_info.error
                     : (res.final_content ? res.final_content : end_info.task_preview));
        free(res.final_content);
        ai_runtime_context_free(&sub);
        coding_hooks_run_subagent_stop(sub_ws_copy,
                                       end_info.agent_id,
                                       end_info.role,
                                       coding_subagent_status_to_string(end_info.status),
                                       end_info.turns_completed,
                                       end_info.total_tokens,
                                       sa_summary);
        coding_hooks_run_notification(sub_ws_copy,
                                      end_info.agent_id,
                                      "subagent_stop",
                                      end_info.role,
                                      coding_subagent_status_to_string(end_info.status));
        coding_sa_emit_event(end_ev, &end_info, end_info.error[0] ? end_info.error : end_info.role);
    } else {
        free(res.final_content);
        ai_runtime_context_free(&sub);
    }
}

void*
coding_sa_worker_thread(void* arg)
{
    subagent_thread_arg_t* targ = (subagent_thread_arg_t*)arg;
    int                    idx = targ->slot_idx;
    unsigned               gen = targ->generation;
    free(targ);
    coding_sa_run_turn(idx, gen, false, NULL, NULL, NULL, NULL, NULL);
    return NULL;
}

void*
coding_sa_sync_worker_thread(void* raw)
{
    subagent_sync_thread_arg_t* arg = (subagent_sync_thread_arg_t*)raw;
    coding_sa_run_turn(arg->slot_idx,
                      arg->gen,
                      true,
                      arg->sync_cancel_token,
                      arg->sync_tool_call_id,
                      arg->sync_on_output_chunk,
                      arg->sync_on_file_diff,
                      arg->sync_cb_udata);
    pthread_mutex_lock(&g_coding_sa_lock);
    arg->done = true;
    pthread_cond_broadcast(&g_coding_sa_cond);
    pthread_mutex_unlock(&g_coding_sa_lock);
    return NULL;
}

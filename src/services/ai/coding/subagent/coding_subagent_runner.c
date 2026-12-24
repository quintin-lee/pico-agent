#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/subagent/coding_subagent_priv.h"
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

static int
sa_git_exec(const char* ws, char* const argv[], char* out_buf, size_t out_cap)
{
    if (out_buf && out_cap > 0) {
        out_buf[0] = '\0';
    }
    int pfd[2] = {-1, -1};
    if (out_buf && out_cap > 0 && pipe(pfd) != 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (pfd[0] >= 0) {
            close(pfd[0]);
            close(pfd[1]);
        }
        return -1;
    }
    if (pid == 0) {
        if (pfd[0] >= 0) {
            close(pfd[0]);
            dup2(pfd[1], STDOUT_FILENO);
            close(pfd[1]);
        } else {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) {
                dup2(dn, STDOUT_FILENO);
                if (dn > STDERR_FILENO) {
                    close(dn);
                }
            }
        }
        int de = open("/dev/null", O_WRONLY);
        if (de >= 0) {
            dup2(de, STDERR_FILENO);
            if (de > STDERR_FILENO) {
                close(de);
            }
        }
        setenv("GIT_TERMINAL_PROMPT", "0", 1);
        if (ws && ws[0] && chdir(ws) != 0) {
            _exit(126);
        }
        execvp("git", argv);
        _exit(127);
    }
    if (pfd[1] >= 0) {
        close(pfd[1]);
    }
    if (pfd[0] >= 0 && out_buf && out_cap > 1) {
        size_t pos = 0;
        while (pos + 1 < out_cap) {
            ssize_t n = read(pfd[0], out_buf + pos, out_cap - 1 - pos);
            if (n > 0) {
                pos += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        out_buf[pos] = '\0';
        close(pfd[0]);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) {
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

bool
coding_sa_create_worktree(const char* base_ws, char* out_wt_path, size_t cap)
{
    if (!base_ws || !base_ws[0] || !out_wt_path || cap == 0) {
        return false;
    }
    char chk[32] = {0};
    char* const chk_argv[] = {(char*)"git", (char*)"rev-parse", (char*)"--is-inside-work-tree", NULL};
    if (sa_git_exec(base_ws, chk_argv, chk, sizeof(chk)) != 0 || strncmp(chk, "true", 4) != 0) {
        return false;
    }
    char tmpl[] = "/tmp/pico-agent-wt-XXXXXX";
    char* dir = mkdtemp(tmpl);
    if (!dir) {
        return false;
    }
    /* Remove empty placeholder dir so git worktree add can create it cleanly */
    rmdir(dir);
    char* const add_argv[] = {
        (char*)"git", (char*)"worktree", (char*)"add", (char*)"--detach", dir, (char*)"HEAD", NULL};
    if (sa_git_exec(base_ws, add_argv, NULL, 0) != 0) {
        return false;
    }
    snprintf(out_wt_path, cap, "%s", dir);
    return true;
}

void
coding_sa_remove_worktree(const char* base_ws, const char* wt_path)
{
    if (!base_ws || !base_ws[0] || !wt_path || !wt_path[0]) {
        return;
    }
    char* const rm_argv[] = {
        (char*)"git", (char*)"worktree", (char*)"remove", (char*)"--force", (char*)wt_path, NULL};
    (void)sa_git_exec(base_ws, rm_argv, NULL, 0);
}

/* -------------------------------------------------------------------------- */
/* Runtime Execution Callbacks                                                */
/* -------------------------------------------------------------------------- */

static void
sa_on_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    (void)id;
    subagent_cb_ctx_t*     bc = (subagent_cb_ctx_t*)udata;
    coding_subagent_info_t info;
    bool                   have_info = false;
    char                   detail[192] = {0};

    pthread_mutex_lock(&g_coding_sa_lock);
    subagent_slot_t* s = &g_coding_sa_slots[bc->slot_idx];
    if (s->used && s->generation == bc->generation) {
        if (bc->is_sync && bc->sync_cancel_token && *bc->sync_cancel_token) {
            atomic_store(&s->cancel_flag, true);
            s->cancel_requested = true;
        }
        snprintf(s->current_tool, sizeof(s->current_tool), "%s", name ? name : "");
        s->updated_at = coding_sa_now_unix();
        char lbuf[256];
        snprintf(lbuf,
                 sizeof(lbuf),
                 "-> %s(%.140s)",
                 name ? name : "tool",
                 args_json ? args_json : "");
        coding_sa_slot_append_log_locked(s, lbuf);
        coding_sa_slot_snapshot_info_locked(s, &info);
        have_info = true;
    }
    pthread_mutex_unlock(&g_coding_sa_lock);

    snprintf(detail, sizeof(detail), "%s", name ? name : "tool");
    if (have_info) {
        coding_sa_emit_event("tool_call", &info, detail);
    }
    if (bc->is_sync && bc->sync_on_output_chunk) {
        char msg[224];
        snprintf(msg,
                 sizeof(msg),
                 "[subagent %s/%s] -> %s\n",
                 have_info ? info.agent_id : "",
                 have_info ? info.role : "",
                 name ? name : "tool");
        bc->sync_on_output_chunk(
            bc->sync_tool_call_id, "stdout", msg, bc->sync_cb_udata);
    }
}

static void
sa_on_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    (void)id;
    subagent_cb_ctx_t*     bc = (subagent_cb_ctx_t*)udata;
    coding_subagent_info_t info;
    bool                   have_info = false;

    pthread_mutex_lock(&g_coding_sa_lock);
    subagent_slot_t* s = &g_coding_sa_slots[bc->slot_idx];
    if (s->used && s->generation == bc->generation) {
        if (bc->is_sync && bc->sync_cancel_token && *bc->sync_cancel_token) {
            atomic_store(&s->cancel_flag, true);
            s->cancel_requested = true;
        }
        s->current_tool[0] = '\0';
        s->updated_at = coding_sa_now_unix();
        char lbuf[256];
        snprintf(lbuf,
                 sizeof(lbuf),
                 "<- %s (%zu B)",
                 name ? name : "tool",
                 result_json ? strlen(result_json) : 0);
        coding_sa_slot_append_log_locked(s, lbuf);
        coding_sa_slot_snapshot_info_locked(s, &info);
        have_info = true;
    }
    pthread_mutex_unlock(&g_coding_sa_lock);

    if (have_info) {
        coding_sa_emit_event("tool_result", &info, name ? name : "tool");
    }
}

static bool
sa_on_steer_poll(char* out_msg, size_t cap, void* udata)
{
    subagent_cb_ctx_t* bc = (subagent_cb_ctx_t*)udata;
    if (!out_msg || cap == 0 || !bc) {
        return false;
    }
    bool got = false;
    pthread_mutex_lock(&g_coding_sa_lock);
    subagent_slot_t* s = &g_coding_sa_slots[bc->slot_idx];
    if (s->used && s->generation == bc->generation) {
        if (bc->is_sync && bc->sync_cancel_token && *bc->sync_cancel_token) {
            atomic_store(&s->cancel_flag, true);
            s->cancel_requested = true;
        }
        if (s->has_pending_steer && s->pending_steer[0]) {
            snprintf(out_msg, cap, "%s", s->pending_steer);
            s->pending_steer[0] = '\0';
            s->has_pending_steer = false;
            s->updated_at = coding_sa_now_unix();
            char lbuf[256];
            snprintf(lbuf, sizeof(lbuf), "[steer] %.180s", out_msg);
            coding_sa_slot_append_log_locked(s, lbuf);
            got = true;
        }
    }
    pthread_mutex_unlock(&g_coding_sa_lock);
    return got;
}

static void
sa_on_file_diff(const char* call_id, const char* path, const char* diff_text, void* udata)
{
    subagent_cb_ctx_t* bc = (subagent_cb_ctx_t*)udata;
    if (bc && bc->is_sync && bc->sync_on_file_diff) {
        bc->sync_on_file_diff(call_id, path, diff_text, bc->sync_cb_udata);
    }
}

/* -------------------------------------------------------------------------- */
/* Core Turn Execution (shared by sync and async workers)                     */
/* -------------------------------------------------------------------------- */

bool
coding_sa_timespec_is_reached(const struct timespec* now, const struct timespec* deadline)
{
    return (now->tv_sec > deadline->tv_sec) ||
           (now->tv_sec == deadline->tv_sec && now->tv_nsec >= deadline->tv_nsec);
}

void
coding_sa_make_wait_slice(struct timespec* slice, const struct timespec* deadline, long slice_ms)
{
    clock_gettime(CLOCK_REALTIME, slice);
    slice->tv_nsec += slice_ms * 1000000L;
    while (slice->tv_nsec >= 1000000000L) {
        slice->tv_sec += 1;
        slice->tv_nsec -= 1000000000L;
    }
    if (deadline && coding_sa_timespec_is_reached(slice, deadline)) {
        *slice = *deadline;
    }
}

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
        .on_tool_call = sa_on_tool_call,
        .on_tool_result = sa_on_tool_result,
        .on_file_diff = sa_on_file_diff,
        .on_steer_poll = sa_on_steer_poll,
    };

    ai_runtime_result_t res = ai_runtime_execute_with_callbacks(NULL, &sub, &cbs, &cb_ctx, NULL);

    coding_subagent_info_t end_info;
    bool                   emit_end = false;
    const char*            end_ev = "completed";

    pthread_mutex_lock(&g_coding_sa_lock);
    s = &g_coding_sa_slots[slot_idx];
    if (s->used && s->generation == gen) {
        if (s->is_worktree && s->worktree_path[0]) {
            char st_buf[256] = {0};
            char df_buf[256] = {0};
            char* const st_argv[] = {(char*)"git", (char*)"status", (char*)"--short", NULL};
            char* const df_argv[] = {(char*)"git", (char*)"diff", (char*)"--stat", NULL};
            (void)sa_git_exec(s->worktree_path, st_argv, st_buf, sizeof(st_buf));
            (void)sa_git_exec(s->worktree_path, df_argv, df_buf, sizeof(df_buf));
            if (df_buf[0] || st_buf[0]) {
                snprintf(s->worktree_diff_stat,
                         sizeof(s->worktree_diff_stat),
                         "%s",
                         df_buf[0] ? df_buf : st_buf);
            } else {
                s->worktree_diff_stat[0] = '\0';
            }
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
        coding_sa_slot_snapshot_info_locked(s, &end_info);
        emit_end = true;
        pthread_cond_broadcast(&g_coding_sa_cond);
    }
    pthread_mutex_unlock(&g_coding_sa_lock);

    char sub_ws_copy[PATH_MAX];
    snprintf(sub_ws_copy, sizeof(sub_ws_copy), "%s", sub.workspace_root);
    char sa_summary[512];
    snprintf(sa_summary,
             sizeof(sa_summary),
             "%s",
             end_info.error[0]
                 ? end_info.error
                 : (res.final_content ? res.final_content : end_info.task_preview));
    free(res.final_content);
    ai_runtime_context_free(&sub);

    if (emit_end) {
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


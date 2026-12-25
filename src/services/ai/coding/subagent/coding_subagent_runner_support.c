#include "services/ai/coding/subagent/coding_subagent_priv.h"
#include "services/ai/coding/subagent/coding_subagent_runner_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    if (out_buf && out_cap > 0 && pipe2(pfd, O_CLOEXEC) != 0) {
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
    pid_t wrc;
    do {
        wrc = waitpid(pid, &status, 0);
    } while (wrc < 0 && errno == EINTR);
    if (wrc != pid) {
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
    char wt_path[PATH_MAX];
    if (snprintf(wt_path, sizeof(wt_path), "%s/wt", dir) >= (int)sizeof(wt_path)) {
        (void)rmdir(dir);
        return false;
    }
    char* const add_argv[] = {
        (char*)"git", (char*)"worktree", (char*)"add", (char*)"--detach", wt_path, (char*)"HEAD", NULL};
    if (sa_git_exec(base_ws, add_argv, NULL, 0) != 0) {
        (void)rmdir(dir);
        return false;
    }
    snprintf(out_wt_path, cap, "%s", wt_path);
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
    size_t len = strlen(wt_path);
    if (len > 3 && strcmp(wt_path + len - 3, "/wt") == 0) {
        char parent[PATH_MAX];
        if (len - 3 < sizeof(parent)) {
            memcpy(parent, wt_path, len - 3);
            parent[len - 3] = '\0';
            if (strncmp(parent, "/tmp/pico-agent-wt-", 19) == 0) {
                (void)rmdir(parent);
            }
        }
    }
}

void
coding_subagent_runner_priv_collect_worktree_diff(const char* worktree_path,
                                                  char*       out_buf,
                                                  size_t      out_cap)
{
    if (!worktree_path || !worktree_path[0] || !out_buf || out_cap == 0) {
        return;
    }
    char        st_buf[256] = {0};
    char        df_buf[256] = {0};
    char* const st_argv[] = {(char*)"git", (char*)"status", (char*)"--short", NULL};
    char* const df_argv[] = {(char*)"git", (char*)"diff", (char*)"--stat", NULL};
    (void)sa_git_exec(worktree_path, st_argv, st_buf, sizeof(st_buf));
    (void)sa_git_exec(worktree_path, df_argv, df_buf, sizeof(df_buf));
    if (df_buf[0] || st_buf[0]) {
        snprintf(out_buf, out_cap, "%s", df_buf[0] ? df_buf : st_buf);
    } else {
        out_buf[0] = '\0';
    }
}

/* -------------------------------------------------------------------------- */
/* Runtime Execution Callbacks                                                */
/* -------------------------------------------------------------------------- */

void
coding_subagent_runner_priv_on_tool_call(const char* id,
                                         const char* name,
                                         const char* args_json,
                                         void*       udata)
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

void
coding_subagent_runner_priv_on_tool_result(const char* id,
                                           const char* name,
                                           const char* result_json,
                                           void*       udata)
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

bool
coding_subagent_runner_priv_on_steer_poll(char* out_msg, size_t cap, void* udata)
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

void
coding_subagent_runner_priv_on_file_diff(const char* call_id,
                                         const char* path,
                                         const char* diff_text,
                                         void*       udata)
{
    subagent_cb_ctx_t* bc = (subagent_cb_ctx_t*)udata;
    if (bc && bc->is_sync && bc->sync_on_file_diff) {
        bc->sync_on_file_diff(call_id, path, diff_text, bc->sync_cb_udata);
    }
}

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

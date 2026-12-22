#include "services/ai/coding/coding_hooks.h"
#include "services/ai/coding/coding_sandbox.h"

#include "csilk/csilk.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HOOK_DEFAULT_TIMEOUT_MS 5000
#define HOOK_MAX_TIMEOUT_MS     30000
#define HOOK_MAX_OUTPUT_BYTES   4096

static pthread_mutex_t   s_hooks_lock = PTHREAD_MUTEX_INITIALIZER;
static ai_coding_hooks_t s_hooks;
static atomic_bool       s_hooks_enabled = true;

void
coding_hooks_set(const ai_coding_hooks_t* hooks)
{
    pthread_mutex_lock(&s_hooks_lock);
    if (hooks) {
        s_hooks = *hooks;
    } else {
        memset(&s_hooks, 0, sizeof(s_hooks));
    }
    pthread_mutex_unlock(&s_hooks_lock);
}

void
coding_hooks_get(ai_coding_hooks_t* out)
{
    if (!out) {
        return;
    }
    pthread_mutex_lock(&s_hooks_lock);
    *out = s_hooks;
    pthread_mutex_unlock(&s_hooks_lock);
}

void
coding_hooks_clear(void)
{
    pthread_mutex_lock(&s_hooks_lock);
    memset(&s_hooks, 0, sizeof(s_hooks));
    pthread_mutex_unlock(&s_hooks_lock);
}

void
coding_hooks_set_enabled(bool enabled)
{
    atomic_store(&s_hooks_enabled, enabled);
}

bool
coding_hooks_is_enabled(void)
{
    return atomic_load(&s_hooks_enabled);
}

size_t
coding_hooks_total_count(void)
{
    pthread_mutex_lock(&s_hooks_lock);
    size_t n = s_hooks.pre_tool_use_count + s_hooks.post_tool_use_count + s_hooks.stop_count +
               s_hooks.pre_compact_count + s_hooks.post_compact_count;
    pthread_mutex_unlock(&s_hooks_lock);
    return n;
}

static int64_t
hook_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static int
effective_hook_timeout_ms(void)
{
    const char* env = getenv("PICO_AGENT_HOOK_TIMEOUT_MS");
    if (env && env[0]) {
        int v = atoi(env);
        if (v >= 200 && v <= HOOK_MAX_TIMEOUT_MS) {
            return v;
        }
    }
    return HOOK_DEFAULT_TIMEOUT_MS;
}

static void
set_fd_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

static void
trim_ws_inplace(char* s)
{
    if (!s) {
        return;
    }
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' ||
                       s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
    size_t start = 0;
    while (s[start] == ' ' || s[start] == '\t' || s[start] == '\n' || s[start] == '\r') {
        start++;
    }
    if (start > 0) {
        memmove(s, s + start, strlen(s + start) + 1);
    }
}

static int
run_single_hook(const char* workspace_root,
                const char* cmd,
                const char* stdin_json,
                char*       out_msg,
                size_t      msg_cap)
{
    if (out_msg && msg_cap > 0) {
        out_msg[0] = '\0';
    }
    if (!cmd || !cmd[0]) {
        return 0;
    }

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        if (in_pipe[0] >= 0) {
            close(in_pipe[0]);
            close(in_pipe[1]);
        }
        if (out_pipe[0] >= 0) {
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        if (err_pipe[0] >= 0) {
            close(err_pipe[0]);
            close(err_pipe[1]);
        }
        return -1;
    }

    char** child_env = coding_shell_build_child_env(AI_SANDBOX_WORKSPACE_WRITE);
    pid_t  pid = fork();
    if (pid < 0) {
        coding_shell_free_child_env(child_env);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        return -1;
    }

    if (pid == 0) {
        (void)setpgid(0, 0);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(err_pipe[0]);
        (void)dup2(in_pipe[0], STDIN_FILENO);
        (void)dup2(out_pipe[1], STDOUT_FILENO);
        (void)dup2(err_pipe[1], STDERR_FILENO);
        if (in_pipe[0] > STDERR_FILENO) {
            close(in_pipe[0]);
        }
        if (out_pipe[1] > STDERR_FILENO) {
            close(out_pipe[1]);
        }
        if (err_pipe[1] > STDERR_FILENO) {
            close(err_pipe[1]);
        }
        if (workspace_root && workspace_root[0]) {
            if (chdir(workspace_root) != 0) {
                /* keep inherited cwd if workspace_root is inaccessible */
            }
        }
        char* const sh_argv[] = {(char*)"sh", (char*)"-c", (char*)cmd, NULL};
        execve("/bin/sh", sh_argv, child_env);
        _exit(127);
    }

    coding_shell_free_child_env(child_env);
    (void)setpgid(pid, pid);
    close(in_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[1]);
    set_fd_nonblock(in_pipe[1]);
    set_fd_nonblock(out_pipe[0]);
    set_fd_nonblock(err_pipe[0]);

    const char* payload = stdin_json ? stdin_json : "{}";
    size_t      payload_len = strlen(payload);
    size_t      in_off = 0;
    bool        in_open = true;
    bool        out_open = true;
    bool        err_open = true;

    char   stdout_buf[HOOK_MAX_OUTPUT_BYTES];
    char   stderr_buf[HOOK_MAX_OUTPUT_BYTES];
    size_t out_len = 0;
    size_t err_len = 0;
    stdout_buf[0] = '\0';
    stderr_buf[0] = '\0';

    int64_t deadline = hook_monotonic_ms() + (int64_t)effective_hook_timeout_ms();
    bool    timed_out = false;

    while (in_open || out_open || err_open) {
        if (hook_monotonic_ms() >= deadline) {
            timed_out = true;
            (void)kill(-pid, SIGKILL);
            break;
        }
        struct pollfd pfds[3];
        nfds_t        nfds = 0;
        int           i_idx = -1, o_idx = -1, e_idx = -1;
        if (in_open) {
            i_idx = (int)nfds;
            pfds[nfds++] = (struct pollfd){.fd = in_pipe[1], .events = POLLOUT};
        }
        if (out_open) {
            o_idx = (int)nfds;
            pfds[nfds++] = (struct pollfd){.fd = out_pipe[0], .events = POLLIN | POLLHUP};
        }
        if (err_open) {
            e_idx = (int)nfds;
            pfds[nfds++] = (struct pollfd){.fd = err_pipe[0], .events = POLLIN | POLLHUP};
        }
        int prc = poll(pfds, nfds, 50);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (i_idx >= 0 && (pfds[i_idx].revents & (POLLOUT | POLLHUP | POLLERR))) {
            if (in_off >= payload_len || (pfds[i_idx].revents & (POLLHUP | POLLERR))) {
                close(in_pipe[1]);
                in_pipe[1] = -1;
                in_open = false;
            } else {
                ssize_t w = write(in_pipe[1], payload + in_off, payload_len - in_off);
                if (w > 0) {
                    in_off += (size_t)w;
                    if (in_off >= payload_len) {
                        close(in_pipe[1]);
                        in_pipe[1] = -1;
                        in_open = false;
                    }
                } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                    close(in_pipe[1]);
                    in_pipe[1] = -1;
                    in_open = false;
                }
            }
        }
        if (o_idx >= 0 && (pfds[o_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            char    tmp[1024];
            ssize_t r = read(out_pipe[0], tmp, sizeof(tmp));
            if (r > 0) {
                size_t room = sizeof(stdout_buf) - 1 - out_len;
                size_t take = (size_t)r < room ? (size_t)r : room;
                if (take > 0) {
                    memcpy(stdout_buf + out_len, tmp, take);
                    out_len += take;
                    stdout_buf[out_len] = '\0';
                }
            } else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                out_open = false;
            }
        }
        if (e_idx >= 0 && (pfds[e_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            char    tmp[1024];
            ssize_t r = read(err_pipe[0], tmp, sizeof(tmp));
            if (r > 0) {
                size_t room = sizeof(stderr_buf) - 1 - err_len;
                size_t take = (size_t)r < room ? (size_t)r : room;
                if (take > 0) {
                    memcpy(stderr_buf + err_len, tmp, take);
                    err_len += take;
                    stderr_buf[err_len] = '\0';
                }
            } else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                err_open = false;
            }
        }
    }

    if (in_pipe[1] >= 0) {
        close(in_pipe[1]);
    }
    close(out_pipe[0]);
    close(err_pipe[0]);

    int status = 0;
    if (timed_out) {
        for (int i = 0; i < 20; i++) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid || w < 0) {
                break;
            }
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 20000000L};
            nanosleep(&ts, NULL);
        }
        if (out_msg && msg_cap > 0) {
            snprintf(out_msg, msg_cap, "hook timed out");
        }
        return -1;
    }

    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }

    trim_ws_inplace(stderr_buf);
    trim_ws_inplace(stdout_buf);
    if (out_msg && msg_cap > 0) {
        const char* pick = stderr_buf[0] ? stderr_buf : stdout_buf;
        snprintf(out_msg, msg_cap, "%s", pick);
    }

    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
}

bool
coding_hooks_run_pre_tool(const char* workspace_root,
                          const char* tool_name,
                          const char* args_json,
                          char*       out_block_reason,
                          size_t      reason_cap)
{
    if (out_block_reason && reason_cap > 0) {
        out_block_reason[0] = '\0';
    }
    if (!atomic_load(&s_hooks_enabled)) {
        return true;
    }
    ai_coding_hooks_t snap;
    pthread_mutex_lock(&s_hooks_lock);
    snap = s_hooks;
    pthread_mutex_unlock(&s_hooks_lock);
    if (snap.pre_tool_use_count == 0) {
        return true;
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_string(payload, "event", "PreToolUse");
    csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
    csilk_json_add_string(payload, "tool_name", tool_name ? tool_name : "");
    csilk_json_t* parsed_args = (args_json && args_json[0]) ? csilk_json_parse(args_json) : NULL;
    if (parsed_args) {
        csilk_json_add_object(payload, "tool_input", parsed_args);
    } else {
        csilk_json_add_string(payload, "tool_input_raw", args_json ? args_json : "");
    }
    char* json_str = csilk_json_serialize(payload, NULL);
    csilk_json_free(payload);

    bool allowed = true;
    for (size_t i = 0; i < snap.pre_tool_use_count; i++) {
        char msg[512] = {0};
        int  rc = run_single_hook(workspace_root, snap.pre_tool_use[i], json_str, msg, sizeof(msg));
        if (rc == 2) {
            allowed = false;
            if (out_block_reason && reason_cap > 0) {
                snprintf(out_block_reason,
                         reason_cap,
                         "%s",
                         msg[0] ? msg : "Blocked by PreToolUse hook (exit 2)");
            }
            break;
        }
    }
    free(json_str);
    return allowed;
}

void
coding_hooks_run_post_tool(const char* workspace_root,
                           const char* tool_name,
                           const char* args_json,
                           const char* result_json,
                           bool        is_error,
                           long        duration_ms)
{
    if (!atomic_load(&s_hooks_enabled)) {
        return;
    }
    ai_coding_hooks_t snap;
    pthread_mutex_lock(&s_hooks_lock);
    snap = s_hooks;
    pthread_mutex_unlock(&s_hooks_lock);
    if (snap.post_tool_use_count == 0) {
        return;
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_string(payload, "event", "PostToolUse");
    csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
    csilk_json_add_string(payload, "tool_name", tool_name ? tool_name : "");
    csilk_json_add_bool(payload, "is_error", is_error);
    csilk_json_add_int(payload, "duration_ms", duration_ms);
    if (args_json && args_json[0]) {
        csilk_json_t* pa = csilk_json_parse(args_json);
        if (pa) {
            csilk_json_add_object(payload, "tool_input", pa);
        } else {
            csilk_json_add_string(payload, "tool_input_raw", args_json);
        }
    }
    if (result_json && result_json[0]) {
        /* Cap hook payload size for large tool outputs */
        size_t rlen = strlen(result_json);
        if (rlen > 8192) {
            char* trunc = (char*)malloc(8193);
            if (trunc) {
                memcpy(trunc, result_json, 8192);
                trunc[8192] = '\0';
                csilk_json_add_string(payload, "tool_output_preview", trunc);
                free(trunc);
            }
        } else {
            csilk_json_add_string(payload, "tool_output", result_json);
        }
    }
    char* json_str = csilk_json_serialize(payload, NULL);
    csilk_json_free(payload);

    for (size_t i = 0; i < snap.post_tool_use_count; i++) {
        char msg[256] = {0};
        (void)run_single_hook(workspace_root, snap.post_tool_use[i], json_str, msg, sizeof(msg));
    }
    free(json_str);
}

void
coding_hooks_run_stop(const char* workspace_root,
                      const char* session_id,
                      const char* status,
                      int         total_tokens,
                      const char* last_message)
{
    if (!atomic_load(&s_hooks_enabled)) {
        return;
    }
    ai_coding_hooks_t snap;
    pthread_mutex_lock(&s_hooks_lock);
    snap = s_hooks;
    pthread_mutex_unlock(&s_hooks_lock);
    if (snap.stop_count == 0) {
        return;
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_string(payload, "event", "Stop");
    csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
    csilk_json_add_string(payload, "session_id", session_id ? session_id : "");
    csilk_json_add_string(payload, "status", status ? status : "ok");
    csilk_json_add_int(payload, "total_tokens", total_tokens);
    if (last_message && last_message[0]) {
        size_t llen = strlen(last_message);
        if (llen > 4096) {
            char* trunc = (char*)malloc(4097);
            if (trunc) {
                memcpy(trunc, last_message, 4096);
                trunc[4096] = '\0';
                csilk_json_add_string(payload, "last_message", trunc);
                free(trunc);
            }
        } else {
            csilk_json_add_string(payload, "last_message", last_message);
        }
    }
    char* json_str = csilk_json_serialize(payload, NULL);
    csilk_json_free(payload);

    for (size_t i = 0; i < snap.stop_count; i++) {
        char msg[256] = {0};
        (void)run_single_hook(workspace_root, snap.stop[i], json_str, msg, sizeof(msg));
    }
    free(json_str);
}

bool
coding_hooks_run_pre_compact(const char* workspace_root,
                             const char* session_id,
                             const char* trigger,
                             size_t      message_count,
                             size_t      estimated_tokens,
                             const char* focus,
                             char*       out_block_reason,
                             size_t      reason_cap)
{
    if (out_block_reason && reason_cap > 0) {
        out_block_reason[0] = '\0';
    }
    if (!atomic_load(&s_hooks_enabled)) {
        return true;
    }
    ai_coding_hooks_t snap;
    pthread_mutex_lock(&s_hooks_lock);
    snap = s_hooks;
    pthread_mutex_unlock(&s_hooks_lock);
    if (snap.pre_compact_count == 0) {
        return true;
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_string(payload, "event", "PreCompact");
    csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
    csilk_json_add_string(payload, "session_id", session_id ? session_id : "");
    csilk_json_add_string(payload, "trigger", trigger ? trigger : "manual");
    csilk_json_add_number(payload, "message_count", (double)message_count);
    csilk_json_add_number(payload, "estimated_tokens", (double)estimated_tokens);
    csilk_json_add_string(payload, "focus", focus ? focus : "");
    char* json_str = csilk_json_serialize(payload, NULL);
    csilk_json_free(payload);

    bool allowed = true;
    for (size_t i = 0; i < snap.pre_compact_count; i++) {
        char msg[512] = {0};
        int  rc = run_single_hook(workspace_root, snap.pre_compact[i], json_str, msg, sizeof(msg));
        if (rc == 2) {
            allowed = false;
            if (out_block_reason && reason_cap > 0) {
                snprintf(out_block_reason,
                         reason_cap,
                         "%s",
                         msg[0] ? msg : "Blocked by PreCompact hook (exit 2)");
            }
            break;
        }
    }
    free(json_str);
    return allowed;
}

void
coding_hooks_run_post_compact(const char* workspace_root,
                              const char* session_id,
                              const char* trigger,
                              const char* strategy,
                              size_t      messages_compacted,
                              size_t      tokens_before,
                              size_t      tokens_after,
                              const char* summary_preview)
{
    if (!atomic_load(&s_hooks_enabled)) {
        return;
    }
    ai_coding_hooks_t snap;
    pthread_mutex_lock(&s_hooks_lock);
    snap = s_hooks;
    pthread_mutex_unlock(&s_hooks_lock);
    if (snap.post_compact_count == 0) {
        return;
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_string(payload, "event", "PostCompact");
    csilk_json_add_string(payload, "workspace_root", workspace_root ? workspace_root : "");
    csilk_json_add_string(payload, "session_id", session_id ? session_id : "");
    csilk_json_add_string(payload, "trigger", trigger ? trigger : "manual");
    csilk_json_add_string(payload, "strategy", strategy ? strategy : "heuristic");
    csilk_json_add_number(payload, "messages_compacted", (double)messages_compacted);
    csilk_json_add_number(payload, "tokens_before", (double)tokens_before);
    csilk_json_add_number(payload, "tokens_after", (double)tokens_after);
    if (summary_preview && summary_preview[0]) {
        size_t slen = strlen(summary_preview);
        if (slen > 4096) {
            char* trunc = (char*)malloc(4097);
            if (trunc) {
                memcpy(trunc, summary_preview, 4096);
                trunc[4096] = '\0';
                csilk_json_add_string(payload, "summary_preview", trunc);
                free(trunc);
            }
        } else {
            csilk_json_add_string(payload, "summary_preview", summary_preview);
        }
    }
    char* json_str = csilk_json_serialize(payload, NULL);
    csilk_json_free(payload);

    for (size_t i = 0; i < snap.post_compact_count; i++) {
        char msg[256] = {0};
        (void)run_single_hook(workspace_root, snap.post_compact[i], json_str, msg, sizeof(msg));
    }
    free(json_str);
}

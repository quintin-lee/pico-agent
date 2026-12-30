#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/context/coding_artifact.h"
#include "services/ai/coding/context/coding_output_sanitizer.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/tools/coding_tools_exec_ledger.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_outline.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/schema.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    const ai_tool_context_t* ctx;
} shell_chunk_bridge_t;

static void
shell_chunk_forward(const char* stream, const char* chunk, void* udata)
{
    shell_chunk_bridge_t* b = (shell_chunk_bridge_t*)udata;
    if (b && b->ctx && b->ctx->on_output_chunk) {
        b->ctx->on_output_chunk(b->ctx->tool_call_id, stream, chunk, b->ctx->callback_udata);
    }
}

static bool
text_has_offline_env_error(const char* text)
{
    if (!text || !text[0]) {
        return false;
    }
    return strstr(text, "NewConnectionError") != NULL ||
           strstr(text, "NameResolutionError") != NULL ||
           strstr(text, "Temporary failure in name resolution") != NULL ||
           strstr(text, "Could not resolve host") != NULL ||
           strstr(text, "not writable by the current user") != NULL ||
           strstr(text, "externally-managed-environment") != NULL ||
           strstr(text, "No module named pip") != NULL ||
           strstr(text, "cannot perform this operation unless you are root") != NULL ||
           strstr(text, "Read-only file system") != NULL ||
           strstr(text, "Network is unreachable") != NULL;
}

static char*
shell_sanitize_output(const ai_tool_context_t* ctx, const char* text, size_t* out_len,
                      bool is_failure, const char* artifact_id)
{
    const char* src = text ? text : "";
    size_t      budget = coding_artifact_adaptive_budget(ctx ? ctx->model_name : NULL);
    char*       clean =
        coding_output_sanitize_failure(src, strlen(src), budget, is_failure, artifact_id, out_len);
    return clean ? clean : strdup(src);
}

char*
coding_tool_exec_shell_exec(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* command = csilk_json_get_string(args, "command");
    if (!command || !command[0]) {
        command = csilk_json_get_string(args, "cmd");
    }
    const char* cwd = csilk_json_get_string(args, "cwd");
    if (!cwd || !cwd[0]) {
        cwd = csilk_json_get_string(args, "workdir");
    }
    int         timeout_ms = (int)db_get_int(args, "timeout_ms");
    bool        login = (csilk_json_get_bool(args, "login") != 0);
    const csilk_json_t* an_node = csilk_json_get(args, "allow_network");
    bool        allow_net = an_node ? csilk_json_as_bool(an_node, false)
                                    : coding_sandbox_get_default_network_access();
    if (!command || !command[0]) {
        return ai_tool_json_error("command is required", 0);
    }

    if (login) {
        char  proc_id[32] = {0};
        int   session_id = -1;
        char* out = NULL;
        bool  running = false;
        int   exit_code = -1;
        bool  truncated = false;
        char  err_buf[256] = {0};
        int total_wait_ms = timeout_ms > 0 ? (timeout_ms > 60000 ? 60000 : timeout_ms) : 30000;
        coding_bg_start_opts_t sopts = {
            .shell = "/bin/sh",
            .login = true,
            .use_pty = false,
            .pty_cols = 120,
            .pty_rows = 24,
            .wait_ms = total_wait_ms,
            .auto_reap_on_exit = true,
            .yield_until_idle = false,
            .max_output_bytes = 0,
            .cancel_token = ctx->cancel_token,
        };
        if (coding_bg_proc_start_unified(ctx->workspace_root,
                                         (const char* const*)ctx->extra_writable_dirs,
                                         ctx->extra_writable_dir_count,
                                         cwd,
                                         command,
                                         ctx->sandbox_mode,
                                         allow_net,
                                         &sopts,
                                         proc_id,
                                         sizeof(proc_id),
                                         &session_id,
                                         &out,
                                         &running,
                                         &exit_code,
                                         &truncated,
                                         err_buf,
                                         sizeof(err_buf)) != 0) {
            free(out);
            return ai_tool_json_error(err_buf[0] ? err_buf : "shell_command failed", 0);
        }
        if (proc_id[0]) {
            coding_bg_ledger_report_start(ctx, proc_id, "shell", command, 0);
        }
        struct timespec start_ts;
        clock_gettime(CLOCK_MONOTONIC, &start_ts);
        int64_t deadline_ms =
            (int64_t)start_ts.tv_sec * 1000LL + start_ts.tv_nsec / 1000000LL + total_wait_ms;
        size_t out_len = out ? strlen(out) : 0;
        while (running && proc_id[0]) {
            struct timespec now_ts;
            clock_gettime(CLOCK_MONOTONIC, &now_ts);
            int64_t now_ms = (int64_t)now_ts.tv_sec * 1000LL + now_ts.tv_nsec / 1000000LL;
            if (now_ms >= deadline_ms || (ctx->cancel_token && *ctx->cancel_token)) {
                break;
            }
            int   rem_ms = (int)(deadline_ms - now_ms);
            char* chunk = NULL;
            bool  c_trunc = false;
            int   prc = coding_bg_proc_poll_unified(proc_id,
                                                  NULL,
                                                  rem_ms,
                                                  false,
                                                  true,
                                                  0,
                                                  ctx->cancel_token,
                                                  NULL,
                                                  NULL,
                                                  0,
                                                  &chunk,
                                                  &running,
                                                  &exit_code,
                                                  &c_trunc,
                                                  NULL,
                                                  0);
            if (chunk && chunk[0]) {
                size_t cl = strlen(chunk);
                char*  nb = (char*)realloc(out, out_len + cl + 1);
                if (nb) {
                    out = nb;
                    memcpy(out + out_len, chunk, cl + 1);
                    out_len += cl;
                }
            }
            free(chunk);
            if (c_trunc) {
                truncated = true;
            }
            if (prc != 0) {
                break;
            }
        }
        bool cancelled = (ctx->cancel_token && *ctx->cancel_token);
        if (running && proc_id[0]) {
            int stop_rc = -1;
            (void)coding_bg_proc_stop(proc_id, &stop_rc, NULL, 0);
            if (exit_code == -1) {
                exit_code = stop_rc;
            }
        }
        if (proc_id[0]) {
            coding_bg_ledger_report_closed(ctx,
                                           proc_id,
                                           cancelled ? CODING_TASK_CLOSE_USER_STOP_TURN
                                                     : (running ? CODING_TASK_CLOSE_HARD_TIMEOUT
                                                                : CODING_TASK_CLOSE_DETACHED_EXITED),
                                           exit_code != -1,
                                           exit_code);
        }
        const char* src = out ? out : "";
        size_t      budget = coding_artifact_adaptive_budget(ctx->model_name);
        char        artifact_id[CODING_ARTIFACT_ID_HEX + 1] = {0};
        char*       display = NULL;
        if (out && out_len > budget &&
            coding_artifact_store(ctx->user_id,
                                  ctx->session_id,
                                  out,
                                  out_len,
                                  artifact_id,
                                  sizeof(artifact_id),
                                  NULL,
                                  0)) {
            display = coding_artifact_preview(out, out_len, budget, exit_code == 0, artifact_id);
        }
        size_t        clean_len = 0;
        char*         clean = shell_sanitize_output(ctx, display ? display : src, &clean_len,
                                                    (exit_code != 0), artifact_id);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_number(res, "exit_code", (double)exit_code);
        csilk_json_add_bool(res, "timed_out", running && !cancelled);
        csilk_json_add_bool(res, "cancelled", cancelled);
        csilk_json_add_bool(res, "truncated", truncated);
        csilk_json_add_bool(res, "network_access", allow_net);
        csilk_json_add_string(res, "sandbox_backend", coding_sandbox_effective_backend_name(ctx->sandbox_mode));
        csilk_json_add_string(res, "stdout", clean ? clean : "");
        csilk_json_add_string(res, "stderr", "");
        if (artifact_id[0]) {
            csilk_json_add_string(res, "artifact_id", artifact_id);
        }
        if (!allow_net && (exit_code != 0 || text_has_offline_env_error(out))) {
            csilk_json_add_string(
                res,
                "hint",
                "Sandbox has network_access=false and read-only $HOME; do not retry package installs or network requests.");
        }
        free(clean);
        free(display);
        free(out);
        return ai_tool_json_serialize_free(res);
    }

    shell_chunk_bridge_t bridge = {.ctx = ctx};
    coding_shell_result_t sres;
    coding_shell_run_ex(ctx->workspace_root,
                        (const char* const*)ctx->extra_writable_dirs,
                        ctx->extra_writable_dir_count,
                        cwd,
                        command,
                        ctx->sandbox_mode,
                        allow_net,
                        timeout_ms,
                        ctx->cancel_token,
                        ctx->on_output_chunk ? shell_chunk_forward : NULL,
                        &bridge,
                        &sres);

    char artifact_id[CODING_ARTIFACT_ID_HEX + 1] = {0};
    if (sres.truncated && sres.log_path[0]) {
        coding_artifact_store_file(ctx->user_id,
                                   ctx->session_id,
                                   sres.log_path,
                                   artifact_id,
                                   sizeof(artifact_id),
                                   NULL,
                                   0);
    }
    size_t        stdout_len = 0;
    size_t        stderr_len = 0;
    char*         stdout_clean = shell_sanitize_output(ctx, sres.stdout_buf, &stdout_len,
                                                       (sres.exit_code != 0), artifact_id);
    char*         stderr_clean = shell_sanitize_output(ctx, sres.stderr_buf, &stderr_len,
                                                       (sres.exit_code != 0), artifact_id);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_number(res, "exit_code", (double)sres.exit_code);
    csilk_json_add_bool(res, "timed_out", sres.timed_out);
    csilk_json_add_bool(res, "cancelled", sres.cancelled);
    csilk_json_add_bool(res, "truncated", sres.truncated);
    csilk_json_add_bool(res, "network_access", allow_net);
    csilk_json_add_string(res, "sandbox_backend", sres.sandbox_backend);
    if (sres.log_path[0]) {
        csilk_json_add_string(res, "log_path", sres.log_path);
    }
    if (artifact_id[0]) {
        csilk_json_add_string(res, "artifact_id", artifact_id);
    }
    csilk_json_add_string(res, "stdout", stdout_clean ? stdout_clean : "");
    csilk_json_add_string(res, "stderr", stderr_clean ? stderr_clean : "");
    if (!allow_net &&
        (sres.exit_code != 0 || text_has_offline_env_error(sres.stdout_buf) ||
         text_has_offline_env_error(sres.stderr_buf))) {
        csilk_json_add_string(
            res,
            "hint",
            "Sandbox has network_access=false and read-only $HOME; do not retry package installs or network requests.");
    }
    free(stdout_clean);
    free(stderr_clean);
    coding_shell_result_free(&sres);
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_shell_command(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    return coding_tool_exec_shell_exec(tool, ctx, args);
}

char*
coding_tool_exec_exec_command(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* command = csilk_json_get_string(args, "cmd");
    if (!command || !command[0]) {
        command = csilk_json_get_string(args, "command");
    }
    if (!command || !command[0]) {
        return ai_tool_json_error("cmd is required", 0);
    }
    const char* cwd = csilk_json_get_string(args, "workdir");
    if (!cwd || !cwd[0]) {
        cwd = csilk_json_get_string(args, "cwd");
    }
    const char* shell = csilk_json_get_string(args, "shell");
    bool        login = (csilk_json_get_bool(args, "login") != 0);
    bool        use_pty = (csilk_json_get_bool(args, "tty") != 0);
    int         cols = (int)db_get_int(args, "cols");
    int         rows = (int)db_get_int(args, "rows");
    int         yield_ms = (int)db_get_int(args, "yield_time_ms");
    if (yield_ms <= 0) {
        yield_ms = 10000;
    }
    int max_tok = (int)db_get_int(args, "max_output_tokens");
    size_t max_bytes = max_tok > 0 ? (size_t)max_tok * 4U : 0;
    const csilk_json_t* an_node = csilk_json_get(args, "allow_network");
    bool allow_net = an_node ? csilk_json_as_bool(an_node, false)
                             : coding_sandbox_get_default_network_access();

    coding_bg_start_opts_t opts = {
        .shell = shell,
        .login = login,
        .use_pty = use_pty,
        .pty_cols = cols > 0 ? cols : 120,
        .pty_rows = rows > 0 ? rows : 24,
        .wait_ms = yield_ms,
        .auto_reap_on_exit = true,
        .yield_until_idle = true,
        .max_output_bytes = max_bytes,
        .cancel_token = ctx->cancel_token,
    };

    char  proc_id[32] = {0};
    int   session_id = -1;
    char* out = NULL;
    bool  running = false;
    int   exit_code = -1;
    bool  truncated = false;
    char  err_buf[256] = {0};
    if (coding_bg_proc_start_unified(ctx->workspace_root,
                                     (const char* const*)ctx->extra_writable_dirs,
                                     ctx->extra_writable_dir_count,
                                     cwd,
                                     command,
                                     ctx->sandbox_mode,
                                     allow_net,
                                     &opts,
                                     proc_id,
                                     sizeof(proc_id),
                                     &session_id,
                                     &out,
                                     &running,
                                     &exit_code,
                                     &truncated,
                                     err_buf,
                                     sizeof(err_buf)) != 0) {
        free(out);
        return ai_tool_json_error(err_buf[0] ? err_buf : "exec_command failed", 0);
    }

    if (running && proc_id[0]) {
        coding_bg_ledger_report_start(ctx, proc_id, use_pty ? "pty" : "exec", command, 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    if (running) {
        csilk_json_add_number(res, "session_id", (double)session_id);
        csilk_json_add_string(res, "proc_id", proc_id);
    } else {
        csilk_json_add_number(res, "exit_code", (double)exit_code);
    }
    csilk_json_add_bool(res, "running", running);
    csilk_json_add_bool(res, "tty", use_pty);
    csilk_json_add_bool(res, "truncated", truncated);
    csilk_json_add_bool(res, "network_access", allow_net);
    csilk_json_add_string(res, "sandbox_backend", coding_sandbox_effective_backend_name(ctx->sandbox_mode));
    csilk_json_add_string(res, "output", out ? out : "");
    if (!allow_net && ((!running && exit_code != 0) || text_has_offline_env_error(out))) {
        csilk_json_add_string(
            res,
            "hint",
            "Sandbox has network_access=false and read-only $HOME; do not retry package installs or network requests.");
    }
    free(out);
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_write_stdin(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    char id_buf[64] = {0};
    const csilk_json_t* sid_node = csilk_json_get(args, "session_id");
    if (sid_node) {
        if (csilk_json_is_number(sid_node)) {
            int64_t sid = csilk_json_as_int64(sid_node, -1);
            if (sid > 0) {
                snprintf(id_buf, sizeof(id_buf), "%lld", (long long)sid);
            }
        } else if (csilk_json_is_string(sid_node)) {
            const char* s = csilk_json_string_value(sid_node);
            if (s && s[0]) {
                snprintf(id_buf, sizeof(id_buf), "%s", s);
            }
        }
    }
    if (!id_buf[0]) {
        const char* pid = csilk_json_get_string(args, "proc_id");
        if (pid && pid[0]) {
            snprintf(id_buf, sizeof(id_buf), "%s", pid);
        }
    }
    if (!id_buf[0]) {
        return ai_tool_json_error("session_id is required", 0);
    }
    const char* chars = csilk_json_get_string(args, "chars");
    if (!chars) {
        chars = csilk_json_get_string(args, "stdin_data");
    }
    int yield_ms = (int)db_get_int(args, "yield_time_ms");
    if (yield_ms <= 0) {
        yield_ms = (int)db_get_int(args, "wait_ms");
    }
    if (yield_ms <= 0) {
        yield_ms = 1000;
    }
    int    max_tok = (int)db_get_int(args, "max_output_tokens");
    size_t max_bytes = max_tok > 0 ? (size_t)max_tok * 4U : 0;
    int    cols = (int)db_get_int(args, "cols");
    int    rows = (int)db_get_int(args, "rows");
    if (cols > 0 && rows > 0) {
        (void)coding_bg_proc_resize(id_buf, cols, rows, NULL, 0);
    }

    int   session_id = -1;
    char  proc_id[32] = {0};
    char* chunk = NULL;
    bool  running = false;
    int   exit_code = -1;
    bool  truncated = false;
    char  err_buf[256] = {0};
    if (coding_bg_proc_poll_unified(id_buf,
                                    chars,
                                    yield_ms,
                                    true,
                                    true,
                                    max_bytes,
                                    ctx ? ctx->cancel_token : NULL,
                                    &session_id,
                                    proc_id,
                                    sizeof(proc_id),
                                    &chunk,
                                    &running,
                                    &exit_code,
                                    &truncated,
                                    err_buf,
                                    sizeof(err_buf)) != 0) {
        free(chunk);
        return ai_tool_json_error(err_buf[0] ? err_buf : "write_stdin failed", 0);
    }
    if (!running && proc_id[0]) {
        coding_bg_ledger_report_closed(ctx,
                                       proc_id,
                                       CODING_TASK_CLOSE_DETACHED_EXITED,
                                       true,
                                       exit_code);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    if (running) {
        csilk_json_add_number(res, "session_id", (double)session_id);
        csilk_json_add_string(res, "proc_id", proc_id);
    } else {
        csilk_json_add_number(res, "exit_code", (double)exit_code);
    }
    csilk_json_add_bool(res, "running", running);
    csilk_json_add_bool(res, "truncated", truncated);
    csilk_json_add_string(res, "output", chunk ? chunk : "");
    free(chunk);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 5b: run_checks                                                        */
/* -------------------------------------------------------------------------- */

#define RUN_CHECKS_MAX_CMDS 12
#define RUN_CHECKS_DEFAULT_TIMEOUT_MS 60000
#define RUN_CHECKS_MAX_TIMEOUT_MS 180000


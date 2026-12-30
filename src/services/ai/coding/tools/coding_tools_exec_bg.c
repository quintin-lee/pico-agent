/* Background/PTY process tools extracted from coding_tools_exec_shell.c to keep
 * both translation units under the 500-line mandatory split threshold:
 * exec_command (spawn + yield) and write_stdin (poll/resize the live process). */
#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/context/coding_artifact.h"
#include "services/ai/coding/context/coding_output_sanitizer.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/tools/coding_tools_exec_ledger.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool
exec_text_has_offline_env_error(const char* text)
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
    if (!allow_net && ((!running && exit_code != 0) || exec_text_has_offline_env_error(out))) {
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
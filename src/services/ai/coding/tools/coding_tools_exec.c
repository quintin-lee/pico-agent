#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/context/coding_bg_proc.h"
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

char*
coding_tool_exec_apply_patch(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    if (ctx->sandbox_mode == AI_SANDBOX_READ_ONLY) {
        return ai_tool_json_error("sandbox_mode is read-only; apply_patch is blocked", 0);
    }
    bool        dry_run = csilk_json_as_bool(csilk_json_get(args, "dry_run"), false);
    bool        best_effort = csilk_json_as_bool(csilk_json_get(args, "best_effort"), false);
    const char* verify_cmd = csilk_json_get_string(args, "verify");
    int         verify_timeout_ms = (int)db_get_int(args, "verify_timeout_ms");
    const char* patch = csilk_json_get_string(args, "patch");
    if (patch && strstr(patch, "*** Begin Patch") != NULL) {
        return coding_apply_codex_patch(ctx, patch, dry_run, best_effort, verify_cmd, verify_timeout_ms);
    }

    const char* rel_path = csilk_json_get_string(args, "path");
    if (!rel_path || !rel_path[0]) {
        return ai_tool_json_error("path is required (unless using *** Begin Patch format)", 0);
    }

    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_git_write = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               rel_path,
                               true,
                               false,
                               allow_git_write,
                               resolved,
                               sizeof(resolved),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid write path", 0);
    }

    bool do_delete = csilk_json_as_bool(csilk_json_get(args, "delete"), false);
    if (do_delete) {
        struct stat st;
        if (stat(resolved, &st) != 0 || !S_ISREG(st.st_mode)) {
            return ai_tool_json_error("delete target does not exist or is not a regular file", 0);
        }
        char* orig_content = read_entire_file(resolved, 8 * 1024 * 1024, NULL);
        if (!orig_content) {
            orig_content = strdup("");
        }
        if (!dry_run && unlink(resolved) != 0) {
            free(orig_content);
            return ai_tool_json_error("failed to delete file", 0);
        }
        const char* disp = make_relative_display(ctx->workspace_root, resolved);
        int         added = 0;
        int         removed = 0;
        char*       diff = coding_diff_generate_simple(disp, orig_content, "", &added, &removed);
        free(orig_content);
        if (!dry_run && ctx->on_file_diff && diff && diff[0]) {
            ctx->on_file_diff(ctx->tool_call_id, disp, diff, ctx->callback_udata);
        }
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        if (dry_run) {
            csilk_json_add_bool(res, "dry_run", true);
        }
        csilk_json_add_string(res, "path", disp);
        csilk_json_add_bool(res, "deleted", true);
        csilk_json_add_number(res, "lines_added", (double)added);
        csilk_json_add_number(res, "lines_removed", (double)removed);
        csilk_json_add_string(res, "diff", diff ? diff : "");
        free(diff);
        if (!dry_run && verify_cmd && verify_cmd[0] &&
            !(ctx->cancel_token && *ctx->cancel_token)) {
            coding_run_apply_patch_verify(ctx, verify_cmd, verify_timeout_ms, res);
        }
        return ai_tool_json_serialize_free(res);
    }

    const char* old_text = csilk_json_get_string(args, "old_text");
    const char* new_text = csilk_json_get_string(args, "new_text");
    bool        create_if_missing = (csilk_json_get_bool(args, "create_if_missing") != 0);
    bool        replace_all = (csilk_json_get_bool(args, "replace_all") != 0);

    bool   existed = (access(resolved, F_OK) == 0);
    size_t old_len = 0;
    char*  orig_content = existed ? read_entire_file(resolved, 8 * 1024 * 1024, &old_len) : strdup("");
    if (!orig_content) {
        return ai_tool_json_error("failed to read target file (missing or too large)", 0);
    }
    if (existed && ((patch && patch[0]) || (old_text && old_text[0])) &&
        buffer_looks_binary(orig_content, old_len)) {
        free(orig_content);
        return ai_tool_json_error("binary file cannot be patched as text", 0);
    }

    char*  updated = NULL;
    size_t updated_len = 0;
    if (patch && patch[0]) {
        if (!existed) {
            free(orig_content);
            return ai_tool_json_error("target file does not exist for unified diff patch", 0);
        }
        if (coding_diff_apply_unified_internal(
                orig_content, patch, &updated, &updated_len, err_buf, sizeof(err_buf)) != 0) {
            free(orig_content);
            return ai_tool_json_error(err_buf[0] ? err_buf : "patch failed", 0);
        }
    } else if (old_text && old_text[0]) {
        if (!existed) {
            free(orig_content);
            return ai_tool_json_error("target file does not exist", 0);
        }
        updated = coding_diff_replace_substring_internal(
            orig_content, old_text, new_text ? new_text : "", replace_all, err_buf, sizeof(err_buf));
        if (!updated) {
            free(orig_content);
            return ai_tool_json_error(err_buf[0] ? err_buf : "replacement failed", 0);
        }
        updated_len = strlen(updated);
    } else if (new_text != NULL && (create_if_missing || !existed || old_len == 0)) {
        updated = strdup(new_text);
        updated_len = updated ? strlen(updated) : 0;
    } else {
        free(orig_content);
        return ai_tool_json_error(
            "provide (old_text + new_text), patch (unified diff or *** Begin Patch), delete=true, or (new_text + create_if_missing=true)",
            0);
    }

    if (!updated) {
        free(orig_content);
        return ai_tool_json_error("out of memory applying patch", 0);
    }

    if (!dry_run) {
        if (ensure_parent_dirs(resolved) != 0 ||
            write_file_atomic(resolved, updated, updated_len) != 0) {
            free(orig_content);
            free(updated);
            return ai_tool_json_error("failed to write file atomically", 0);
        }
    }

    const char* disp = make_relative_display(ctx->workspace_root, resolved);
    int         added = 0;
    int         removed = 0;
    char*       diff = coding_diff_generate_simple(disp, orig_content, updated, &added, &removed);
    free(orig_content);
    free(updated);

    if (!dry_run && ctx->on_file_diff && diff && diff[0]) {
        ctx->on_file_diff(ctx->tool_call_id, disp, diff, ctx->callback_udata);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    if (dry_run) {
        csilk_json_add_bool(res, "dry_run", true);
    }
    csilk_json_add_string(res, "path", disp);
    csilk_json_add_bool(res, "created", !existed);
    csilk_json_add_number(res, "lines_added", (double)added);
    csilk_json_add_number(res, "lines_removed", (double)removed);
    csilk_json_add_string(res, "diff", diff ? diff : "");
    free(diff);
    if (!dry_run && verify_cmd && verify_cmd[0] &&
        !(ctx->cancel_token && *ctx->cancel_token)) {
        coding_run_apply_patch_verify(ctx, verify_cmd, verify_timeout_ms, res);
    }
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 5: shell_exec                                                         */
/* -------------------------------------------------------------------------- */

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

static const char*
effective_sb_backend_name(ai_sandbox_mode_t sb_mode)
{
    const char* forced_sb = getenv("PICO_AGENT_SANDBOX_BACKEND");
    if (sb_mode == AI_SANDBOX_DANGER_FULL_ACCESS) {
        return "danger-full-access";
    }
    if (forced_sb && strcasecmp(forced_sb, "landlock") == 0) {
        return coding_landlock_available() ? "landlock" : "direct";
    }
    if (forced_sb && strcasecmp(forced_sb, "direct") == 0) {
        return "direct";
    }
    if (coding_bwrap_available()) {
        return "bwrap";
    }
    if (coding_landlock_available()) {
        return "landlock";
    }
    return "direct";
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
        coding_bg_start_opts_t sopts = {
            .shell = "/bin/sh",
            .login = true,
            .use_pty = false,
            .pty_cols = 120,
            .pty_rows = 24,
            .wait_ms = timeout_ms > 0 ? (timeout_ms > 60000 ? 60000 : timeout_ms) : 30000,
            .auto_reap_on_exit = true,
            .yield_until_idle = false,
            .max_output_bytes = 0,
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
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_number(res, "exit_code", (double)exit_code);
        csilk_json_add_bool(res, "timed_out", running);
        csilk_json_add_bool(res, "cancelled", false);
        csilk_json_add_bool(res, "truncated", truncated);
        csilk_json_add_bool(res, "network_access", allow_net);
        csilk_json_add_string(res, "sandbox_backend", effective_sb_backend_name(ctx->sandbox_mode));
        csilk_json_add_string(res, "stdout", out ? out : "");
        csilk_json_add_string(res, "stderr", "");
        if (!allow_net && (exit_code != 0 || text_has_offline_env_error(out))) {
            csilk_json_add_string(
                res,
                "hint",
                "Sandbox has network_access=false and read-only $HOME; do not retry package installs or network requests.");
        }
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
    csilk_json_add_string(res, "stdout", sres.stdout_buf ? sres.stdout_buf : "");
    csilk_json_add_string(res, "stderr", sres.stderr_buf ? sres.stderr_buf : "");
    if (!allow_net &&
        (sres.exit_code != 0 || text_has_offline_env_error(sres.stdout_buf) ||
         text_has_offline_env_error(sres.stderr_buf))) {
        csilk_json_add_string(
            res,
            "hint",
            "Sandbox has network_access=false and read-only $HOME; do not retry package installs or network requests.");
    }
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
    csilk_json_add_string(res, "sandbox_backend", effective_sb_backend_name(ctx->sandbox_mode));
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

typedef struct {
    char                  name[128];
    const char*           command;
    const char*           cwd;
    int                   timeout_ms;
    bool                  executed;
    bool                  skipped;
    bool                  passed;
    bool                  timed_out;
    bool                  cancelled;
    int                   exit_code;
    int64_t               duration_ms;
    coding_shell_result_t sres;
} run_check_item_t;

typedef struct {
    const ai_tool_context_t* ctx;
    bool                     allow_net;
    run_check_item_t*        items;
    size_t                   count;
    size_t                   next_idx;
    pthread_mutex_t          lock;
} run_check_pool_t;


static void*
run_check_worker(void* arg)
{
    run_check_pool_t* p = (run_check_pool_t*)arg;
    for (;;) {
        pthread_mutex_lock(&p->lock);
        if (p->next_idx >= p->count) {
            pthread_mutex_unlock(&p->lock);
            break;
        }
        size_t idx = p->next_idx++;
        pthread_mutex_unlock(&p->lock);

        run_check_item_t* it = &p->items[idx];
        if (p->ctx->cancel_token && *p->ctx->cancel_token) {
            it->skipped = true;
            it->cancelled = true;
            it->exit_code = -1;
            continue;
        }

        int64_t t0 = coding_rc_now_ms();
        coding_shell_run_ex(p->ctx->workspace_root,
                            (const char* const*)p->ctx->extra_writable_dirs,
                            p->ctx->extra_writable_dir_count,
                            it->cwd,
                            it->command,
                            p->ctx->sandbox_mode,
                            p->allow_net,
                            it->timeout_ms,
                            p->ctx->cancel_token,
                            NULL,
                            NULL,
                            &it->sres);
        it->duration_ms = coding_rc_now_ms() - t0;
        it->executed = true;
        it->exit_code = it->sres.exit_code;
        it->timed_out = it->sres.timed_out;
        it->cancelled = it->sres.cancelled;
        it->passed = (!it->timed_out && !it->cancelled && it->exit_code == 0);
    }
    return NULL;
}

char*
coding_tool_exec_run_checks(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const csilk_json_t* cmds = csilk_json_get_array(args, "commands");
    if (!cmds || !csilk_json_is_array(cmds) || csilk_json_array_size(cmds) == 0) {
        return ai_tool_json_error("commands must be a non-empty array (1..12 items)", 0);
    }
    size_t n = csilk_json_array_size(cmds);
    if (n > RUN_CHECKS_MAX_CMDS) {
        n = RUN_CHECKS_MAX_CMDS;
    }

    int concurrency = (int)db_get_int(args, "concurrency");
    if (concurrency <= 0) {
        concurrency = 4;
    }
    if (concurrency > 8) {
        concurrency = 8;
    }
    int default_timeout = (int)db_get_int(args, "timeout_ms");
    if (default_timeout <= 0) {
        default_timeout = RUN_CHECKS_DEFAULT_TIMEOUT_MS;
    }
    if (default_timeout > RUN_CHECKS_MAX_TIMEOUT_MS) {
        default_timeout = RUN_CHECKS_MAX_TIMEOUT_MS;
    }
    const char* out_mode_raw = csilk_json_get_string(args, "output_mode");
    bool        compact = true;
    const char* out_mode_label = "compact";
    if (out_mode_raw && strcasecmp(out_mode_raw, "full") == 0) {
        compact = false;
        out_mode_label = "full";
    }
    const csilk_json_t* an_node = csilk_json_get(args, "allow_network");
    bool allow_net = an_node ? csilk_json_as_bool(an_node, false)
                             : coding_sandbox_get_default_network_access();

    run_check_item_t items[RUN_CHECKS_MAX_CMDS];
    memset(items, 0, sizeof(items));
    size_t valid_n = 0;
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* entry = csilk_json_array_get(cmds, i);
        if (!entry || !csilk_json_is_object(entry)) {
            continue;
        }
        const char* cmd = csilk_json_get_string(entry, "command");
        if (!cmd || !cmd[0]) {
            continue;
        }
        run_check_item_t* it = &items[valid_n];
        const char*       nm = csilk_json_get_string(entry, "name");
        if (nm && nm[0]) {
            snprintf(it->name, sizeof(it->name), "%s", nm);
        } else {
            snprintf(it->name, sizeof(it->name), "check_%zu", valid_n + 1);
        }
        it->command = cmd;
        const char* cwd = csilk_json_get_string(entry, "cwd");
        it->cwd = (cwd && cwd[0]) ? cwd : NULL;
        int tmo = (int)db_get_int(entry, "timeout_ms");
        if (tmo <= 0) {
            tmo = default_timeout;
        }
        if (tmo > RUN_CHECKS_MAX_TIMEOUT_MS) {
            tmo = RUN_CHECKS_MAX_TIMEOUT_MS;
        }
        it->timeout_ms = tmo;
        it->exit_code = -1;
        valid_n++;
    }
    if (valid_n == 0) {
        return ai_tool_json_error("no valid commands found in commands array", 0);
    }

    int64_t          t_all_start = coding_rc_now_ms();
    run_check_pool_t pool = {
        .ctx = ctx,
        .allow_net = allow_net,
        .items = items,
        .count = valid_n,
        .next_idx = 0,
        .lock = PTHREAD_MUTEX_INITIALIZER,
    };

    size_t    worker_n = (size_t)concurrency < valid_n ? (size_t)concurrency : valid_n;
    pthread_t threads[8];
    bool      started[8] = {false};
    if (worker_n <= 1) {
        run_check_worker(&pool);
    } else {
        for (size_t w = 0; w < worker_n; w++) {
            if (pthread_create(&threads[w], NULL, run_check_worker, &pool) == 0) {
                started[w] = true;
            }
        }
        bool any_started = false;
        for (size_t w = 0; w < worker_n; w++) {
            if (started[w]) {
                any_started = true;
                pthread_join(threads[w], NULL);
            }
        }
        if (!any_started) {
            run_check_worker(&pool);
        }
    }
    pthread_mutex_destroy(&pool.lock);
    int64_t total_ms = coding_rc_now_ms() - t_all_start;

    int           passed = 0;
    int           failed = 0;
    int           skipped = 0;
    bool          any_cancelled = false;
    csilk_json_t* results = csilk_json_array();

    for (size_t i = 0; i < valid_n; i++) {
        run_check_item_t* it = &items[i];
        if (it->cancelled) {
            any_cancelled = true;
        }
        if (it->skipped) {
            skipped++;
        } else if (it->passed) {
            passed++;
        } else {
            failed++;
        }

        char summary[256];
        if (it->skipped) {
            snprintf(summary, sizeof(summary), "SKIP %.120s (cancelled)", it->name);
        } else if (it->cancelled) {
            snprintf(summary, sizeof(summary), "CANCEL %.120s (%lldms)", it->name, (long long)it->duration_ms);
        } else if (it->timed_out) {
            snprintf(summary, sizeof(summary), "TIMEOUT %.120s (%lldms)", it->name, (long long)it->duration_ms);
        } else if (it->passed) {
            snprintf(summary, sizeof(summary), "PASS %.120s (%lldms)", it->name, (long long)it->duration_ms);
        } else {
            snprintf(summary,
                     sizeof(summary),
                     "FAIL %.120s (exit %d, %lldms)",
                     it->name,
                     it->exit_code,
                     (long long)it->duration_ms);
        }

        csilk_json_t* ro = csilk_json_object();
        csilk_json_add_string(ro, "name", it->name);
        csilk_json_add_string(ro, "command", it->command);
        csilk_json_add_number(ro, "exit_code", (double)it->exit_code);
        csilk_json_add_bool(ro, "passed", it->passed);
        csilk_json_add_bool(ro, "timed_out", it->timed_out);
        csilk_json_add_bool(ro, "cancelled", it->cancelled);
        csilk_json_add_bool(ro, "skipped", it->skipped);
        csilk_json_add_number(ro, "duration_ms", (double)it->duration_ms);
        csilk_json_add_string(ro, "summary", summary);
        if (it->sres.log_path[0]) {
            csilk_json_add_string(ro, "log_path", it->sres.log_path);
        }
        bool include_output = !it->skipped && (!compact || !it->passed || it->timed_out || it->cancelled);
        if (include_output) {
            csilk_json_add_string(ro, "stdout", it->sres.stdout_buf ? it->sres.stdout_buf : "");
            csilk_json_add_string(ro, "stderr", it->sres.stderr_buf ? it->sres.stderr_buf : "");
        }
        csilk_json_array_append(results, ro);
        if (it->executed) {
            coding_shell_result_free(&it->sres);
        }
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", (failed == 0 && !any_cancelled));
    csilk_json_add_number(res, "passed", (double)passed);
    csilk_json_add_number(res, "failed", (double)failed);
    csilk_json_add_number(res, "skipped", (double)skipped);
    csilk_json_add_bool(res, "cancelled", any_cancelled);
    csilk_json_add_number(res, "duration_ms", (double)total_ms);
    csilk_json_add_string(res, "output_mode", out_mode_label);
    csilk_json_add_array(res, "results", results);
    return ai_tool_json_serialize_free(res);
}


/* -------------------------------------------------------------------------- */
/* Tool 8-10: shell_start / shell_poll / shell_stop                           */
/* -------------------------------------------------------------------------- */

char*
coding_tool_exec_shell_start(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* command = csilk_json_get_string(args, "command");
    const char* cwd = csilk_json_get_string(args, "cwd");
    if (!cwd || !cwd[0]) {
        cwd = csilk_json_get_string(args, "workdir");
    }
    const csilk_json_t* an_node = csilk_json_get(args, "allow_network");
    bool        allow_net = an_node ? csilk_json_as_bool(an_node, false)
                                    : coding_sandbox_get_default_network_access();
    bool        use_pty = (csilk_json_get_bool(args, "tty") != 0);
    int         cols = (int)db_get_int(args, "cols");
    int         rows = (int)db_get_int(args, "rows");
    int         wait_ms = (int)db_get_int(args, "wait_ms");
    if (wait_ms <= 0) {
        wait_ms = (int)db_get_int(args, "yield_time_ms");
    }
    if (!command || !command[0]) {
        return ai_tool_json_error("command is required", 0);
    }
    char  proc_id[32] = {0};
    char* initial_out = NULL;
    bool  running = false;
    int   exit_code = -1;
    char  err_buf[256] = {0};
    if (coding_bg_proc_start_pty(ctx->workspace_root,
                                 (const char* const*)ctx->extra_writable_dirs,
                                 ctx->extra_writable_dir_count,
                                 cwd,
                                 command,
                                 ctx->sandbox_mode,
                                 allow_net,
                                 use_pty,
                                 cols > 0 ? cols : 120,
                                 rows > 0 ? rows : 24,
                                 wait_ms > 0 ? wait_ms : 500,
                                 proc_id,
                                 sizeof(proc_id),
                                 &initial_out,
                                 &running,
                                 &exit_code,
                                 err_buf,
                                 sizeof(err_buf)) != 0) {
        free(initial_out);
        return ai_tool_json_error(err_buf[0] ? err_buf : "failed to start background process", 0);
    }
    const char* sb_backend = "direct";
    const char* forced_sb = getenv("PICO_AGENT_SANDBOX_BACKEND");
    if (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS) {
        sb_backend = "danger-full-access";
    } else if (forced_sb && strcasecmp(forced_sb, "landlock") == 0) {
        sb_backend = coding_landlock_available() ? "landlock" : "direct";
    } else if (forced_sb && strcasecmp(forced_sb, "direct") == 0) {
        sb_backend = "direct";
    } else if (coding_bwrap_available()) {
        sb_backend = "bwrap";
    } else if (coding_landlock_available()) {
        sb_backend = "landlock";
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "proc_id", proc_id);
    csilk_json_add_bool(res, "running", running);
    csilk_json_add_bool(res, "tty", use_pty);
    csilk_json_add_string(res, "sandbox_backend", sb_backend);
    csilk_json_add_number(res, "exit_code", (double)exit_code);
    csilk_json_add_string(res, "output", initial_out ? initial_out : "");
    free(initial_out);
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_shell_poll(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* proc_id = csilk_json_get_string(args, "proc_id");
    const char* stdin_data = csilk_json_get_string(args, "stdin_data");
    if (!stdin_data) {
        stdin_data = csilk_json_get_string(args, "chars");
    }
    int         wait_ms = (int)db_get_int(args, "wait_ms");
    if (wait_ms <= 0) {
        wait_ms = (int)db_get_int(args, "yield_time_ms");
    }
    if (!proc_id || !proc_id[0]) {
        return ai_tool_json_error("proc_id is required", 0);
    }
    char* chunk = NULL;
    bool  running = false;
    int   exit_code = -1;
    char  err_buf[256] = {0};
    if (coding_bg_proc_poll_cancel(proc_id,
                                   stdin_data,
                                   wait_ms > 0 ? wait_ms : 500,
                                   ctx ? ctx->cancel_token : NULL,
                                   &chunk,
                                   &running,
                                   &exit_code,
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
        free(chunk);
        return ai_tool_json_error(err_buf[0] ? err_buf : "poll failed", 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "proc_id", proc_id);
    csilk_json_add_bool(res, "running", running);
    csilk_json_add_number(res, "exit_code", (double)exit_code);
    csilk_json_add_string(res, "output", chunk ? chunk : "");
    free(chunk);
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_shell_stop(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    (void)ctx;
    const char* proc_id = csilk_json_get_string(args, "proc_id");
    const char* sig_name = csilk_json_get_string(args, "signal");
    int         sig = SIGTERM;
    if (sig_name && sig_name[0]) {
        if (strcasecmp(sig_name, "INT") == 0 || strcasecmp(sig_name, "SIGINT") == 0) {
            sig = SIGINT;
        } else if (strcasecmp(sig_name, "KILL") == 0 || strcasecmp(sig_name, "SIGKILL") == 0) {
            sig = SIGKILL;
        }
    }
    if (!proc_id || !proc_id[0]) {
        return ai_tool_json_error("proc_id is required", 0);
    }
    int  exit_code = -1;
    char err_buf[256] = {0};
    if (coding_bg_proc_stop_signal(proc_id, sig, &exit_code, err_buf, sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "stop failed", 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "proc_id", proc_id);
    csilk_json_add_bool(res, "stopped", true);
    csilk_json_add_number(res, "exit_code", (double)exit_code);
    return ai_tool_json_serialize_free(res);
}


#include "cli/app_server/app_server_priv.h"

#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <limits.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void
app_srv_handle_command_exec(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* command = params ? csilk_json_get_string(params, "command") : NULL;
    if (!command || !command[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "command is required");
        return;
    }
    const char* cwd = params ? csilk_json_get_string(params, "cwd") : NULL;
    if (!cwd || !cwd[0]) {
        cwd = params ? csilk_json_get_string(params, "workdir") : NULL;
    }
    int timeout_ms = params ? (int)csilk_json_as_int64(csilk_json_get(params, "timeout_ms"), 30000) : 30000;
    if (timeout_ms <= 0) {
        timeout_ms = 30000;
    }
    if (coding_exec_policy_match_rule(command) == AI_EXEC_RULE_FORBID) {
        app_srv_send_error_with_id(srv, id_node, -32003, "command forbidden by exec_policy");
        return;
    }

    char              ws[PATH_MAX];
    char              extra_buf[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    const char*       extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t            extra_cnt = 0;
    ai_sandbox_mode_t sb;
    bool              restricted = false;
    bool              default_net = false;
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    sb = srv->sandbox;
    restricted = srv->coding_cfg.workspace_trust_restricted;
    default_net = srv->coding_cfg.has_sandbox_network ? srv->coding_cfg.sandbox_network_access : false;
    for (size_t i = 0; i < srv->extra_writable_dir_count && i < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        snprintf(extra_buf[i], PATH_MAX, "%s", srv->extra_writable_dirs[i]);
        extra_ptrs[extra_cnt++] = extra_buf[i];
    }
    pthread_mutex_unlock(&srv->state_lock);

    const csilk_json_t* an_node = params ? csilk_json_get(params, "allow_network") : NULL;
    bool allow_net = an_node ? csilk_json_as_bool(an_node, false) : default_net;
    if (restricted || (sb == AI_SANDBOX_READ_ONLY && allow_net)) {
        allow_net = false;
    }

    const csilk_json_t* tty_n = params ? csilk_json_get(params, "tty") : NULL;
    const csilk_json_t* int_n = params ? csilk_json_get(params, "interactive") : NULL;
    bool use_pty = (tty_n && csilk_json_as_bool(tty_n, false)) ||
                   (int_n && csilk_json_as_bool(int_n, false));
    if (use_pty) {
        int cols = params ? (int)csilk_json_as_int64(csilk_json_get(params, "cols"), 120) : 120;
        int rows = params ? (int)csilk_json_as_int64(csilk_json_get(params, "rows"), 24) : 24;
        const csilk_json_t* sz_obj = params ? csilk_json_get_object(params, "size") : NULL;
        if (sz_obj) {
            int sc = (int)csilk_json_as_int64(csilk_json_get(sz_obj, "cols"), 0);
            int sr = (int)csilk_json_as_int64(csilk_json_get(sz_obj, "rows"), 0);
            if (sc > 0) cols = sc;
            if (sr > 0) rows = sr;
        }
        int wait_ms = params ? (int)csilk_json_as_int64(csilk_json_get(params, "yield_time_ms"), 0) : 0;
        if (wait_ms <= 0 && params) {
            wait_ms = (int)csilk_json_as_int64(csilk_json_get(params, "wait_ms"), 300);
        }
        coding_bg_start_opts_t sopts = {
            .shell = "/bin/sh",
            .login = false,
            .use_pty = true,
            .pty_cols = cols > 0 ? cols : 120,
            .pty_rows = rows > 0 ? rows : 24,
            .wait_ms = wait_ms > 0 ? wait_ms : 300,
            .auto_reap_on_exit = false,
            .yield_until_idle = true,
            .max_output_bytes = 0,
            .cancel_token = &srv->shutdown_requested,
        };
        char  proc_id[32] = {0};
        int   session_id = -1;
        char* out = NULL;
        bool  running = false;
        int   exit_code = -1;
        bool  truncated = false;
        char  err_buf[256] = {0};
        if (coding_bg_proc_start_unified(ws,
                                         extra_cnt > 0 ? extra_ptrs : NULL,
                                         extra_cnt,
                                         cwd,
                                         command,
                                         sb,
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
            app_srv_send_error_with_id(srv, id_node, -32005, err_buf[0] ? err_buf : "failed to start PTY process");
            return;
        }
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        csilk_json_add_string(res, "processId", proc_id);
        csilk_json_add_string(res, "proc_id", proc_id);
        csilk_json_add_int(res, "session_id", session_id);
        csilk_json_add_bool(res, "running", running);
        csilk_json_add_bool(res, "tty", true);
        csilk_json_add_int(res, "exit_code", exit_code);
        csilk_json_add_bool(res, "truncated", truncated);
        csilk_json_add_string(res, "output", out ? out : "");
        free(out);
        app_srv_send_result_with_id(srv, id_node, res);
        return;
    }

    coding_shell_result_t sres;
    coding_shell_run_ex(ws,
                        extra_cnt > 0 ? extra_ptrs : NULL,
                        extra_cnt,
                        cwd,
                        command,
                        sb,
                        allow_net,
                        timeout_ms,
                        &srv->shutdown_requested,
                        NULL,
                        NULL,
                        &sres);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_int(res, "exit_code", sres.exit_code);
    csilk_json_add_bool(res, "timed_out", sres.timed_out);
    csilk_json_add_bool(res, "cancelled", sres.cancelled);
    csilk_json_add_bool(res, "truncated", sres.truncated);
    csilk_json_add_string(res, "sandbox_backend", sres.sandbox_backend);
    csilk_json_add_string(res, "stdout", sres.stdout_buf ? sres.stdout_buf : "");
    csilk_json_add_string(res, "stderr", sres.stderr_buf ? sres.stderr_buf : "");
    coding_shell_result_free(&sres);
    app_srv_send_result_with_id(srv, id_node, res);
}

static const char*
resolve_process_id_param(const csilk_json_t* params)
{
    if (!params) return NULL;
    const char* pid = csilk_json_get_string(params, "processId");
    if (!pid || !pid[0]) pid = csilk_json_get_string(params, "proc_id");
    return (pid && pid[0]) ? pid : NULL;
}

void
app_srv_handle_command_exec_write(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* pid = resolve_process_id_param(params);
    if (!pid) {
        app_srv_send_error_with_id(srv, id_node, -32602, "processId (or proc_id) is required");
        return;
    }
    const char* chars = params ? csilk_json_get_string(params, "chars") : NULL;
    if (!chars && params) chars = csilk_json_get_string(params, "stdin");
    char* decoded = NULL;
    if (!chars && params) {
        const char* b64 = csilk_json_get_string(params, "deltaBase64");
        if (b64 && b64[0]) {
            size_t blen = strlen(b64);
            decoded = (char*)calloc(1, blen + 4);
            if (decoded) {
                int dl = EVP_DecodeBlock((unsigned char*)decoded, (const unsigned char*)b64, (int)blen);
                if (dl > 0) {
                    if (blen >= 1 && b64[blen - 1] == '=') dl--;
                    if (blen >= 2 && b64[blen - 2] == '=') dl--;
                    if (dl < 0) dl = 0;
                    decoded[dl] = '\0';
                    chars = decoded;
                }
            }
        }
    }
    int wait_ms = params ? (int)csilk_json_as_int64(csilk_json_get(params, "yield_time_ms"), 0) : 0;
    if (wait_ms <= 0 && params) {
        wait_ms = (int)csilk_json_as_int64(csilk_json_get(params, "wait_ms"), 250);
    }
    int   sid = -1;
    char  out_pid[32] = {0};
    char* chunk = NULL;
    bool  running = false;
    int   exit_code = -1;
    bool  truncated = false;
    char  err[256] = {0};
    int   rc = coding_bg_proc_poll_unified(pid,
                                           chars,
                                           wait_ms > 0 ? wait_ms : 250,
                                           true,
                                           false,
                                           0,
                                           NULL,
                                           &sid,
                                           out_pid,
                                           sizeof(out_pid),
                                           &chunk,
                                           &running,
                                           &exit_code,
                                           &truncated,
                                           err,
                                           sizeof(err));
    free(decoded);
    if (rc != 0) {
        free(chunk);
        app_srv_send_error_with_id(srv, id_node, -32004, err[0] ? err : "process write/poll failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "processId", out_pid[0] ? out_pid : pid);
    csilk_json_add_string(res, "proc_id", out_pid[0] ? out_pid : pid);
    csilk_json_add_int(res, "session_id", sid);
    csilk_json_add_bool(res, "running", running);
    csilk_json_add_int(res, "exit_code", exit_code);
    csilk_json_add_bool(res, "truncated", truncated);
    csilk_json_add_string(res, "output", chunk ? chunk : "");
    free(chunk);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_command_exec_resize(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* pid = resolve_process_id_param(params);
    if (!pid) {
        app_srv_send_error_with_id(srv, id_node, -32602, "processId (or proc_id) is required");
        return;
    }
    int cols = params ? (int)csilk_json_as_int64(csilk_json_get(params, "cols"), 0) : 0;
    int rows = params ? (int)csilk_json_as_int64(csilk_json_get(params, "rows"), 0) : 0;
    const csilk_json_t* sz = params ? csilk_json_get_object(params, "size") : NULL;
    if (sz) {
        int sc = (int)csilk_json_as_int64(csilk_json_get(sz, "cols"), 0);
        int sr = (int)csilk_json_as_int64(csilk_json_get(sz, "rows"), 0);
        if (sc > 0) cols = sc;
        if (sr > 0) rows = sr;
    }
    if (cols <= 0 || rows <= 0) {
        app_srv_send_error_with_id(srv, id_node, -32602, "positive cols and rows are required");
        return;
    }
    char err[256] = {0};
    if (coding_bg_proc_resize(pid, cols, rows, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32004, err[0] ? err : "PTY resize failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "processId", pid);
    csilk_json_add_int(res, "cols", cols);
    csilk_json_add_int(res, "rows", rows);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_command_exec_terminate(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* pid = resolve_process_id_param(params);
    if (!pid) {
        app_srv_send_error_with_id(srv, id_node, -32602, "processId (or proc_id) is required");
        return;
    }
    const char* sig_name = params ? csilk_json_get_string(params, "signal") : NULL;
    int         sig = SIGTERM;
    if (sig_name && sig_name[0]) {
        if (strcasecmp(sig_name, "INT") == 0 || strcasecmp(sig_name, "SIGINT") == 0) {
            sig = SIGINT;
        } else if (strcasecmp(sig_name, "KILL") == 0 || strcasecmp(sig_name, "SIGKILL") == 0) {
            sig = SIGKILL;
        }
    }
    int  ec = -1;
    char err[256] = {0};
    if (coding_bg_proc_stop_signal(pid, sig, &ec, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32004, err[0] ? err : "process terminate failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "processId", pid);
    csilk_json_add_bool(res, "stopped", true);
    csilk_json_add_int(res, "exit_code", ec);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_process_list(app_server_t* srv, const csilk_json_t* id_node)
{
    coding_bg_proc_info_t infos[8];
    size_t                n = coding_bg_proc_list(infos, 8);
    csilk_json_t*         arr = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "proc_id", infos[i].proc_id);
        csilk_json_add_int(o, "pid", (int64_t)infos[i].pid);
        csilk_json_add_string(o, "command", infos[i].command);
        csilk_json_add_bool(o, "running", infos[i].running);
        csilk_json_add_int(o, "exit_code", infos[i].exit_code);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "processes", arr);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_process_stop(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* pid = params ? csilk_json_get_string(params, "proc_id") : NULL;
    if (!pid || !pid[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "proc_id is required");
        return;
    }
    if (strcmp(pid, "all") == 0) {
        coding_bg_proc_stop_all();
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        csilk_json_add_string(res, "proc_id", "all");
        app_srv_send_result_with_id(srv, id_node, res);
        return;
    }
    int  ec = -1;
    char err[256] = {0};
    if (coding_bg_proc_stop(pid, &ec, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32004, err[0] ? err : "process not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "proc_id", pid);
    csilk_json_add_int(res, "exit_code", ec);
    app_srv_send_result_with_id(srv, id_node, res);
}

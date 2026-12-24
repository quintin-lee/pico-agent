#include "cli/app_server/app_server_priv.h"
#include "cli/exec/coding_cli.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/model/vision.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/web_search_tool.h"

#include <errno.h>
#include <limits.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

void
app_srv_handle_workspace_set(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* path = params ? csilk_json_get_string(params, "path") : NULL;
    const char* sandbox_s = params ? csilk_json_get_string(params, "sandbox_mode") : NULL;
    const char* approval_s = params ? csilk_json_get_string(params, "approval_policy") : NULL;
    bool        reset_session = params ? (csilk_json_get_bool(params, "reset_session") != 0) : false;

    char next_real[PATH_MAX] = {0};
    if (path && path[0]) {
        if (!realpath(path, next_real)) {
            app_srv_send_error_with_id(srv, id_node, -32602, "workspace path does not exist");
            return;
        }
    }

    pthread_mutex_lock(&srv->state_lock);
    if (next_real[0]) {
        snprintf(srv->workspace_root, sizeof(srv->workspace_root), "%s", next_real);
        pico_coding_config_load(srv->workspace_root, NULL, &srv->coding_cfg);
    }
    if (sandbox_s && sandbox_s[0]) {
        srv->sandbox = ai_sandbox_mode_from_string(sandbox_s);
    }
    if (approval_s && approval_s[0]) {
        srv->approval = ai_approval_policy_from_string(approval_s);
    }
    const csilk_json_t* add_dirs = params ? csilk_json_get_array(params, "add_dirs") : NULL;
    if (add_dirs && csilk_json_is_array(add_dirs)) {
        srv->extra_writable_dir_count = 0;
        size_t adn = csilk_json_array_size(add_dirs);
        for (size_t i = 0; i < adn && srv->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
            const char* ds = csilk_json_string_value(csilk_json_array_get(add_dirs, i));
            if (ds && ds[0]) {
                snprintf(srv->extra_writable_dirs[srv->extra_writable_dir_count++],
                         PATH_MAX,
                         "%s",
                         ds);
            }
        }
    }
    char old_sid_copy[64] = {0};
    if (reset_session) {
        snprintf(old_sid_copy, sizeof(old_sid_copy), "%s", srv->session_id);
        csilk_json_free(srv->history);
        srv->history = csilk_json_array();
        pico_cli_session_generate_id(srv->session_id, sizeof(srv->session_id));
        srv->session_title[0] = '\0';
        ai_approval_session_cache_clear(&srv->approval_cache);
    }
    char ws_copy[PATH_MAX];
    char sid_copy[64];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    snprintf(sid_copy, sizeof(sid_copy), "%s", srv->session_id);
    ai_sandbox_mode_t    sb = srv->sandbox;
    ai_approval_policy_t ap = srv->approval;
    pthread_mutex_unlock(&srv->state_lock);

    if (reset_session && old_sid_copy[0]) {
        coding_hooks_run_session_end(ws_copy, old_sid_copy, "workspace_reset");
    }

    char* hook_ctx = NULL;
    if (next_real[0] || reset_session) {
        coding_hooks_run_session_start(ws_copy, sid_copy, reset_session ? "reset" : "workspace_set", &hook_ctx);
    }

    char* branch = NULL;
    char* status = NULL;
    coding_get_git_diff(ws_copy, &branch, &status, NULL);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "workspace_root", ws_copy);
    csilk_json_add_string(res, "sandbox_mode", ai_sandbox_mode_to_string(sb));
    csilk_json_add_string(res, "approval_policy", ai_approval_policy_to_string(ap));
    csilk_json_add_string(res, "git_branch", branch ? branch : "");
    csilk_json_add_string(res, "git_status", status ? status : "");
    if (hook_ctx && hook_ctx[0]) {
        csilk_json_add_string(res, "session_start_context", hook_ctx);
    }
    free(hook_ctx);
    free(branch);
    free(status);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_git_diff(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    char* branch = NULL;
    char* status = NULL;
    char* diff = NULL;
    coding_get_git_diff(ws_copy, &branch, &status, &diff);

    bool diff_truncated = false;
    if (diff) {
        size_t dlen = strlen(diff);
        const size_t max_diff_bytes = 24576;
        if (dlen > max_diff_bytes) {
            size_t cut = max_diff_bytes;
            while (cut > 0 && ((unsigned char)diff[cut] & 0xC0) == 0x80) {
                cut--;
            }
            const char* note = "\n... [diff truncated]\n";
            size_t nlen = strlen(note);
            char* trimmed = (char*)malloc(cut + nlen + 1);
            if (trimmed) {
                memcpy(trimmed, diff, cut);
                memcpy(trimmed + cut, note, nlen + 1);
                free(diff);
                diff = trimmed;
                diff_truncated = true;
            } else {
                diff[cut] = '\0';
                diff_truncated = true;
            }
        }
        /* Replace any invalid UTF-8 byte sequences (e.g. mid-char truncation from shell_run) so yyjson never fails */
        unsigned char* u = (unsigned char*)diff;
        size_t         ulen = strlen(diff);
        for (size_t i = 0; i < ulen; ) {
            unsigned char b0 = u[i];
            if (b0 < 0x80) {
                i++;
            } else if ((b0 & 0xE0) == 0xC0 && i + 1 < ulen && (u[i + 1] & 0xC0) == 0x80 && b0 >= 0xC2) {
                i += 2;
            } else if ((b0 & 0xF0) == 0xE0 && i + 2 < ulen && (u[i + 1] & 0xC0) == 0x80 && (u[i + 2] & 0xC0) == 0x80) {
                i += 3;
            } else if ((b0 & 0xF8) == 0xF0 && i + 3 < ulen && (u[i + 1] & 0xC0) == 0x80 && (u[i + 2] & 0xC0) == 0x80 && (u[i + 3] & 0xC0) == 0x80 && b0 <= 0xF4) {
                i += 4;
            } else {
                u[i++] = '?';
            }
        }
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "branch", branch ? branch : "");
    csilk_json_add_string(res, "status", status ? status : "");
    csilk_json_add_string(res, "diff", diff ? diff : "");
    csilk_json_add_bool(res, "truncated", diff_truncated);
    free(branch);
    free(status);
    free(diff);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_skills_list(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    coding_skill_meta_t items[64];
    size_t              cnt = coding_skills_discover(ws_copy, items, 64);
    csilk_json_t*       arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", items[i].name);
        csilk_json_add_string(o, "description", items[i].description);
        csilk_json_add_string(o, "display_name", items[i].display_name);
        csilk_json_add_string(o, "short_description", items[i].short_description);
        csilk_json_add_string(o, "default_prompt", items[i].default_prompt);
        csilk_json_add_bool(o, "allow_implicit_invocation", items[i].allow_implicit_invocation);
        csilk_json_add_string(o, "source", items[i].source);
        csilk_json_add_string(o, "path", items[i].path);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "skills", arr);
    app_srv_send_result_with_id(srv, id_node, res);
}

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

static bool
app_shell_escape_sq(const char* src, char* out, size_t cap)
{
    if (!out || cap < 3) {
        return false;
    }
    size_t pos = 0;
    out[pos++] = '\'';
    for (const char* p = src ? src : ""; *p; p++) {
        if (*p == '\'') {
            if (pos + 4 >= cap) {
                return false;
            }
            memcpy(out + pos, "'\\''", 4);
            pos += 4;
        } else {
            if (pos + 2 >= cap) {
                return false;
            }
            out[pos++] = *p;
        }
    }
    if (pos + 2 > cap) {
        return false;
    }
    out[pos++] = '\'';
    out[pos] = '\0';
    return true;
}

void
app_srv_handle_prompts_list(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    coding_prompt_meta_t items[64];
    size_t               cnt = coding_prompts_discover(ws_copy, items, 64);
    csilk_json_t*        arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", items[i].name);
        csilk_json_add_string(o, "description", items[i].description);
        csilk_json_add_string(o, "argument_hint", items[i].argument_hint);
        csilk_json_add_string(o, "source", items[i].source);
        csilk_json_add_string(o, "path", items[i].path);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "prompts", arr);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_workspace_files(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* query = params ? csilk_json_get_string(params, "query") : "";
    int         limit = params ? (int)csilk_json_as_int64(csilk_json_get(params, "limit"), 30) : 30;
    if (limit <= 0) limit = 30;
    if (limit > 100) limit = 100;
    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    char*  items[100] = {0};
    size_t n = pico_cli_find_workspace_files(ws_copy, query ? query : "", items, (size_t)limit);
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        if (items[i]) {
            csilk_json_array_append(arr, csilk_json_string_new(items[i]));
            free(items[i]);
        }
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "files", arr);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_review_start(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* mode = params ? csilk_json_get_string(params, "mode") : "uncommitted";
    const char* ref = params ? csilk_json_get_string(params, "ref") : NULL;
    const char* instr = params ? csilk_json_get_string(params, "instructions") : NULL;
    char        ws_copy[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    char cmd[PATH_MAX * 2 + 128];
    char esc_ref[PATH_MAX];
    if (mode && strcmp(mode, "commit") == 0 && ref && ref[0]) {
        if (!app_shell_escape_sq(ref, esc_ref, sizeof(esc_ref))) {
            app_srv_send_error_with_id(srv, id_node, -32602, "invalid commit ref");
            return;
        }
        snprintf(cmd, sizeof(cmd), "git show --stat --patch -- %s", esc_ref);
    } else if (mode && strcmp(mode, "base") == 0 && ref && ref[0]) {
        if (!app_shell_escape_sq(ref, esc_ref, sizeof(esc_ref))) {
            app_srv_send_error_with_id(srv, id_node, -32602, "invalid base ref");
            return;
        }
        snprintf(cmd, sizeof(cmd), "git diff --stat -- %s...HEAD && git diff -- %s...HEAD", esc_ref, esc_ref);
    } else {
        snprintf(cmd, sizeof(cmd), "git status --short && git diff HEAD");
    }
    coding_shell_result_t sres;
    coding_shell_run(ws_copy, NULL, cmd, AI_SANDBOX_READ_ONLY, false, 8000, NULL, NULL, NULL, &sres);
    const char* diff = (sres.stdout_buf && sres.stdout_buf[0]) ? sres.stdout_buf : "(empty diff)";
    size_t      full_len = strlen(diff);
    bool        truncated = full_len > 48000;
    size_t      take_len = truncated ? 48000 : full_len;
    size_t      pcap = take_len + 1024;
    char*       rprompt = (char*)malloc(pcap);
    if (!rprompt) {
        coding_shell_result_free(&sres);
        app_srv_send_error_with_id(srv, id_node, -32000, "out of memory");
        return;
    }
    snprintf(rprompt,
             pcap,
             "Perform a read-only code review of the changes below.%s%s\n```diff\n%.*s\n```%s",
             instr ? "\nNotes: " : "",
             instr ? instr : "",
             (int)take_len,
             diff,
             truncated ? "\n[diff truncated at 48KB; use read_file / shell_exec to inspect remaining files]" : "");
    coding_shell_result_free(&sres);

    csilk_json_t* tp = csilk_json_object();
    csilk_json_add_string(tp, "prompt", rprompt);
    csilk_json_add_string(tp, "session_id", "review");
    csilk_json_add_string(tp, "sandbox_mode", "read-only");
    free(rprompt);
    app_srv_handle_turn_start(srv, id_node, tp);
    csilk_json_free(tp);
}

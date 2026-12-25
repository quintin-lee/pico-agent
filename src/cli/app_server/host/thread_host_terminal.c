#include "cli/app_server/host/thread_host_repo_priv.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

static th_terminal_t*
ensure_term_table_locked(thread_host_t* h)
{
    if (!h->terminals) {
        h->terminals = calloc(TH_MAX_TERMINALS, sizeof(th_terminal_t));
        h->terminal_count = h->terminals ? TH_MAX_TERMINALS : 0;
    }
    return (th_terminal_t*)h->terminals;
}

static th_terminal_t*
find_term_locked(thread_host_t* h, const char* tid)
{
    if (!h->terminals || !tid || !tid[0]) return NULL;
    th_terminal_t* tbl = (th_terminal_t*)h->terminals;
    for (size_t i = 0; i < h->terminal_count; i++) {
        if (tbl[i].used && strcmp(tbl[i].terminal_id, tid) == 0) {
            return &tbl[i];
        }
    }
    return NULL;
}

static csilk_json_t*
term_to_json(const th_terminal_t* tm)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "terminalId", tm->terminal_id);
    csilk_json_add_string(o, "projectId", tm->project_id);
    csilk_json_add_string(o, "cwd", tm->cwd);
    csilk_json_add_string(o, "title", tm->title);
    csilk_json_add_bool(o, "running", tm->running);
    csilk_json_add_int(o, "exitCode", tm->exit_code);
    csilk_json_add_int(o, "createdAt", tm->created_at);
    return o;
}

static void*
term_pump_main(void* arg)
{
    thread_host_t* h = (thread_host_t*)arg;
    for (;;) {
        char ids[TH_MAX_TERMINALS][32];
        size_t n = 0;
        pthread_mutex_lock(&h->lock);
        while (!h->shutdown_requested) {
            n = 0;
            th_terminal_t* tbl = (th_terminal_t*)h->terminals;
            if (tbl) {
                for (size_t i = 0; i < h->terminal_count; i++) {
                    if (tbl[i].used && tbl[i].running) {
                        snprintf(ids[n++], sizeof(ids[0]), "%s", tbl[i].terminal_id);
                    }
                }
            }
            if (n > 0) break;
            pthread_cond_wait(&h->term_cond, &h->lock);
        }
        bool stop = h->shutdown_requested;
        pthread_mutex_unlock(&h->lock);
        if (stop) break;

        for (size_t i = 0; i < n; i++) {
            char* chunk = NULL;
            bool running = false;
            int exit_code = -1;
            bool trunc = false;
            int rc = coding_bg_proc_poll_unified(ids[i], NULL, 0, false, false, 0,
                                                 &h->shutdown_requested, NULL, NULL, 0,
                                                 &chunk, &running, &exit_code, &trunc, NULL, 0);
            bool emit_exit = false;
            pthread_mutex_lock(&h->lock);
            th_terminal_t* tm = find_term_locked(h, ids[i]);
            if (tm) {
                if (rc != 0) {
                    tm->running = false;
                    if (!tm->exit_emitted) { tm->exit_emitted = true; emit_exit = true; }
                    exit_code = tm->exit_code;
                } else {
                    tm->running = running;
                    tm->exit_code = exit_code;
                    if (!running && !tm->exit_emitted) {
                        tm->exit_emitted = true;
                        emit_exit = true;
                    }
                }
            }
            pthread_mutex_unlock(&h->lock);

            if (chunk && chunk[0]) {
                bool dummy = false;
                th_sanitize_utf8_cap(&chunk, 0, &dummy);
                csilk_json_t* notif = csilk_json_object();
                csilk_json_add_string(notif, "terminalId", ids[i]);
                csilk_json_add_string(notif, "data", chunk);
                csilk_json_add_bool(notif, "running", running);
                csilk_json_add_int(notif, "exitCode", exit_code);
                th_send_notification(h, "terminal/output", notif);
            }
            free(chunk);

            if (emit_exit) {
                csilk_json_t* notif = csilk_json_object();
                csilk_json_add_string(notif, "terminalId", ids[i]);
                csilk_json_add_int(notif, "exitCode", exit_code);
                th_send_notification(h, "terminal/exited", notif);
            }
        }
        struct timespec ts = {0, 40 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void
ensure_pump_started_locked(thread_host_t* h)
{
    if (!h->term_thread_started) {
        if (pthread_create(&h->term_thread, NULL, term_pump_main, h) == 0) {
            h->term_thread_started = true;
        }
    }
    pthread_cond_broadcast(&h->term_cond);
}

void
th_handle_term_start(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    th_repo_target_t t;
    char err[256] = {0};
    if (!th_resolve_repo_target(h, params, &t, err, sizeof(err))) {
        th_send_error(h, id_node, -32003, err);
        return;
    }
    const char* cmd = params ? csilk_json_get_string(params, "command") : NULL;
    if (cmd && cmd[0] && coding_exec_policy_match_rule(cmd) == AI_EXEC_RULE_FORBID) {
        th_send_error(h, id_node, -32003, "command forbidden by exec_policy");
        return;
    }
    const char* title = params ? csilk_json_get_string(params, "title") : NULL;
    int cols = params ? (int)csilk_json_as_int64(csilk_json_get(params, "cols"), 100) : 100;
    int rows = params ? (int)csilk_json_as_int64(csilk_json_get(params, "rows"), 24) : 24;
    if (cols < 20) cols = 20;
    if (cols > 400) cols = 400;
    if (rows < 5) rows = 5;
    if (rows > 120) rows = 120;

    bool allow_net = false;
    if (params && csilk_json_get(params, "allowNetwork")) {
        allow_net = csilk_json_as_bool(csilk_json_get(params, "allowNetwork"), false);
    }
    if (t.sandbox == AI_SANDBOX_READ_ONLY || t.approval == AI_APPROVAL_UNTRUSTED) {
        allow_net = false;
    }
    const char* launch_cmd = (cmd && cmd[0]) ? cmd :
        ((access("/bin/bash", X_OK) == 0) ? "exec /bin/bash -i" : "exec /bin/sh -i");

    coding_bg_start_opts_t opts = {
        .shell = "/bin/sh",
        .login = false,
        .use_pty = true,
        .pty_cols = cols,
        .pty_rows = rows,
        .wait_ms = 200,
        .auto_reap_on_exit = false,
        .yield_until_idle = true,
        .max_output_bytes = 0,
        .cancel_token = &h->shutdown_requested,
    };
    char proc_id[32] = {0};
    char* init_out = NULL;
    bool running = false;
    int exit_code = -1;
    bool trunc = false;
    if (coding_bg_proc_start_unified(t.cwd, NULL, 0, t.cwd, launch_cmd,
                                     t.sandbox, allow_net, &opts,
                                     proc_id, sizeof(proc_id), NULL, &init_out,
                                     &running, &exit_code, &trunc, err, sizeof(err)) != 0) {
        free(init_out);
        th_send_error(h, id_node, -32005, err[0] ? err : "failed to start terminal");
        return;
    }

    csilk_json_t* tj = NULL;
    pthread_mutex_lock(&h->lock);
    th_terminal_t* tbl = ensure_term_table_locked(h);
    th_terminal_t* slot = NULL;
    if (tbl) {
        for (size_t i = 0; i < h->terminal_count; i++) {
            if (!tbl[i].used) { slot = &tbl[i]; break; }
        }
        if (!slot) {
            for (size_t i = 0; i < h->terminal_count; i++) {
                if (!tbl[i].running) { slot = &tbl[i]; break; }
            }
        }
    }
    if (!slot) {
        pthread_mutex_unlock(&h->lock);
        free(init_out);
        (void)coding_bg_proc_stop_signal(proc_id, SIGTERM, NULL, NULL, 0);
        th_send_error(h, id_node, -32000, "maximum terminal limit reached");
        return;
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = true;
    slot->running = running;
    slot->exit_emitted = !running;
    slot->exit_code = exit_code;
    slot->created_at = (int64_t)time(NULL);
    snprintf(slot->terminal_id, sizeof(slot->terminal_id), "%s", proc_id);
    snprintf(slot->project_id, sizeof(slot->project_id), "%s", t.proj_id);
    snprintf(slot->cwd, sizeof(slot->cwd), "%s", t.cwd);
    const char* base = strrchr(t.cwd, '/');
    snprintf(slot->title, sizeof(slot->title), "%s", (title && title[0]) ? title : (base && base[1] ? base + 1 : "Shell"));
    tj = term_to_json(slot);
    ensure_pump_started_locked(h);
    pthread_mutex_unlock(&h->lock);

    bool dummy = false;
    th_sanitize_utf8_cap(&init_out, 0, &dummy);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "terminal", tj);
    csilk_json_add_string(res, "initialOutput", init_out ? init_out : "");
    free(init_out);
    th_send_result(h, id_node, res);
}

void
th_handle_term_write(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "terminalId") : NULL;
    const char* data = params ? csilk_json_get_string(params, "data") : NULL;
    if (!tid || !tid[0] || !data) {
        th_send_error(h, id_node, -32602, "terminalId and data are required");
        return;
    }
    pthread_mutex_lock(&h->lock);
    bool ok_id = (find_term_locked(h, tid) != NULL);
    pthread_mutex_unlock(&h->lock);
    if (!ok_id) {
        th_send_error(h, id_node, -32004, "terminal not found");
        return;
    }
    char* chunk = NULL;
    bool running = false;
    int exit_code = -1;
    bool trunc = false;
    char err[256] = {0};
    int rc = coding_bg_proc_poll_unified(tid, data, 15, true, false, 0, NULL, NULL, NULL, 0,
                                         &chunk, &running, &exit_code, &trunc, err, sizeof(err));
    if (rc != 0) {
        free(chunk);
        th_send_error(h, id_node, -32004, err[0] ? err : "terminal write failed");
        return;
    }
    pthread_mutex_lock(&h->lock);
    th_terminal_t* tm = find_term_locked(h, tid);
    if (tm) { tm->running = running; tm->exit_code = exit_code; }
    pthread_mutex_unlock(&h->lock);
    bool dummy = false;
    th_sanitize_utf8_cap(&chunk, 0, &dummy);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "output", chunk ? chunk : "");
    csilk_json_add_bool(res, "running", running);
    csilk_json_add_int(res, "exitCode", exit_code);
    free(chunk);
    th_send_result(h, id_node, res);
}

void
th_handle_term_poll(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "terminalId") : NULL;
    if (!tid || !tid[0]) { th_send_error(h, id_node, -32602, "terminalId is required"); return; }
    int wait_ms = params ? (int)csilk_json_as_int64(csilk_json_get(params, "waitMs"), 0) : 0;
    if (wait_ms < 0) wait_ms = 0;
    if (wait_ms > 2000) wait_ms = 2000;
    pthread_mutex_lock(&h->lock);
    bool ok_id = (find_term_locked(h, tid) != NULL);
    pthread_mutex_unlock(&h->lock);
    if (!ok_id) { th_send_error(h, id_node, -32004, "terminal not found"); return; }
    char* chunk = NULL;
    bool running = false;
    int exit_code = -1;
    char err[256] = {0};
    int rc = coding_bg_proc_poll_unified(tid, NULL, wait_ms, false, false, 0, NULL, NULL, NULL, 0,
                                         &chunk, &running, &exit_code, NULL, err, sizeof(err));
    if (rc != 0) { free(chunk); th_send_error(h, id_node, -32004, err[0] ? err : "terminal poll failed"); return; }
    bool dummy = false;
    th_sanitize_utf8_cap(&chunk, 0, &dummy);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "output", chunk ? chunk : "");
    csilk_json_add_bool(res, "running", running);
    csilk_json_add_int(res, "exitCode", exit_code);
    free(chunk);
    th_send_result(h, id_node, res);
}

void
th_handle_term_resize(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "terminalId") : NULL;
    int cols = params ? (int)csilk_json_as_int64(csilk_json_get(params, "cols"), 0) : 0;
    int rows = params ? (int)csilk_json_as_int64(csilk_json_get(params, "rows"), 0) : 0;
    if (!tid || !tid[0] || cols <= 0 || rows <= 0) {
        th_send_error(h, id_node, -32602, "terminalId, cols, and rows are required");
        return;
    }
    char err[256] = {0};
    if (coding_bg_proc_resize(tid, cols, rows, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32004, err[0] ? err : "resize failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    th_send_result(h, id_node, res);
}

void
th_handle_term_terminate(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "terminalId") : NULL;
    if (!tid || !tid[0]) { th_send_error(h, id_node, -32602, "terminalId is required"); return; }
    const char* sig_s = params ? csilk_json_get_string(params, "signal") : NULL;
    int sig = SIGTERM;
    if (sig_s && (strcasecmp(sig_s, "INT") == 0 || strcasecmp(sig_s, "SIGINT") == 0)) sig = SIGINT;
    else if (sig_s && (strcasecmp(sig_s, "KILL") == 0 || strcasecmp(sig_s, "SIGKILL") == 0)) sig = SIGKILL;
    int ec = -1;
    (void)coding_bg_proc_stop_signal(tid, sig, &ec, NULL, 0);
    pthread_mutex_lock(&h->lock);
    th_terminal_t* tm = find_term_locked(h, tid);
    if (tm && sig != SIGINT) tm->used = false;
    else if (tm) tm->exit_code = ec;
    pthread_mutex_unlock(&h->lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_int(res, "exitCode", ec);
    th_send_result(h, id_node, res);
}

void
th_handle_term_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* pfilter = params ? csilk_json_get_string(params, "projectId") : NULL;
    csilk_json_t* arr = csilk_json_array();
    pthread_mutex_lock(&h->lock);
    th_terminal_t* tbl = (th_terminal_t*)h->terminals;
    if (tbl) {
        for (size_t i = 0; i < h->terminal_count; i++) {
            if (!tbl[i].used) continue;
            if (pfilter && pfilter[0] && strcmp(tbl[i].project_id, pfilter) != 0) continue;
            csilk_json_array_append(arr, term_to_json(&tbl[i]));
        }
    }
    pthread_mutex_unlock(&h->lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "terminals", arr);
    th_send_result(h, id_node, res);
}

void
th_terminal_stop_all(thread_host_t* h)
{
    pthread_mutex_lock(&h->lock);
    h->shutdown_requested = true;
    pthread_cond_broadcast(&h->term_cond);
    pthread_mutex_unlock(&h->lock);
    if (h->term_thread_started) {
        (void)pthread_join(h->term_thread, NULL);
        h->term_thread_started = false;
    }
    coding_bg_proc_stop_all();
    pthread_mutex_lock(&h->lock);
    free(h->terminals);
    h->terminals = NULL;
    h->terminal_count = 0;
    pthread_mutex_unlock(&h->lock);
}

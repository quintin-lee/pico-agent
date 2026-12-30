#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/app_server_priv.h"
#include "cli/config/coding_config_priv.h"
#include "cli/session/coding_session.h"
#include "services/ai/coding/hooks/coding_plugin_hooks.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

int64_t
th_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

void
th_add_warning(thread_host_t* h, const char* msg)
{
    if (!h || !msg || !msg[0] || h->warning_count >= APP_HOST_MAX_WARNINGS) {
        return;
    }
    h->warnings[h->warning_count++] = strdup(msg);
}

const char*
th_runtime_name(th_worker_state_t st, bool last_turn_error)
{
    switch (st) {
    case TH_WORKER_RUNNING:
        return "running";
    case TH_WORKER_WAITING_APPROVAL:
        return "waiting-approval";
    case TH_WORKER_WAITING_INPUT:
        return "waiting-input";
    case TH_WORKER_IDLE:
        return last_turn_error ? "error" : "idle";
    default:
        return last_turn_error ? "error" : "idle";
    }
}

void
th_trim_inplace(char* s)
{
    if (!s) return;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    char* p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) {
        memmove(s, p, strlen(p) + 1);
    }
}

static void
write_raw_line_locked(thread_host_t* h, const char* s, size_t len)
{
    if (h->transport_is_ws && h->transport_write_fd > 0) {
        (void)app_srv_ws_send_text(h->transport_write_fd, s, len);
    } else if (h->transport_write_fd > 0) {
        size_t off = 0;
        while (off < len) {
            ssize_t w = write(h->transport_write_fd, s + off, len - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (w == 0) break;
            off += (size_t)w;
        }
        ssize_t nl;
        do { nl = write(h->transport_write_fd, "\n", 1); } while (nl < 0 && errno == EINTR);
        (void)nl;
    } else {
        fwrite(s, 1, len, stdout);
        fputc('\n', stdout);
        fflush(stdout);
    }
}

static void
write_json_msg(thread_host_t* h, csilk_json_t* msg)
{
    size_t len = 0;
    char* s = csilk_json_serialize(msg, &len);
    if (!s) return;
    pthread_mutex_lock(&h->stdout_lock);
    write_raw_line_locked(h, s, len);
    pthread_mutex_unlock(&h->stdout_lock);
    free(s);
}

static void
append_id_copy(csilk_json_t* msg, const csilk_json_t* id_node)
{
    if (id_node && (csilk_json_is_number(id_node) || csilk_json_is_string(id_node))) {
        csilk_json_t* cp = csilk_json_copy(id_node);
        if (cp) {
            csilk_json_add_object(msg, "id", cp);
            return;
        }
    }
    csilk_json_add_null(msg, "id");
}

void
th_send_notification(thread_host_t* h, const char* method, csilk_json_t* params)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    csilk_json_add_string(msg, "method", method);
    if (params) csilk_json_add_object(msg, "params", params);
    write_json_msg(h, msg);
    csilk_json_free(msg);
}

void
th_send_result(thread_host_t* h, const csilk_json_t* id_node, csilk_json_t* result)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    append_id_copy(msg, id_node);
    csilk_json_add_object(msg, "result", result ? result : csilk_json_object());
    write_json_msg(h, msg);
    csilk_json_free(msg);
}

void
th_send_error(thread_host_t* h, const csilk_json_t* id_node, int code, const char* text)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    append_id_copy(msg, id_node);
    csilk_json_t* err = csilk_json_object();
    csilk_json_add_int(err, "code", code);
    csilk_json_add_string(err, "message", text ? text : "error");
    csilk_json_add_object(msg, "error", err);
    write_json_msg(h, msg);
    csilk_json_free(msg);
}

static bool
parse_idle_timeout_ms(int64_t* out_ms)
{
    *out_ms = (int64_t)APP_HOST_IDLE_WORKER_SEC * 1000LL;
    const char* env = getenv("PICO_AGENT_THREAD_HOST_IDLE_MS");
    if (!env || !env[0]) {
        return true;
    }
    char* end = NULL;
    errno = 0;
    long long v = strtoll(env, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v <= 0) {
        fprintf(stderr, "app-server --thread-host: invalid PICO_AGENT_THREAD_HOST_IDLE_MS='%s' (must be positive integer)\n", env);
        return false;
    }
    *out_ms = (int64_t)v;
    return true;
}

static void
handle_initialize(thread_host_t* h, const csilk_json_t* id_node)
{
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "server", "pico-agent-thread-host");
    csilk_json_add_string(res, "mode", "thread-host");
    csilk_json_add_string(res, "version", "0.1.0");
    csilk_json_add_string(res, "home", h->pico_home);
    csilk_json_t* caps = csilk_json_object();
    csilk_json_add_bool(caps, "threadHost", true);
    csilk_json_add_bool(caps, "projects", true);
    csilk_json_add_bool(caps, "threads", true);
    csilk_json_add_bool(caps, "steer", true);
    csilk_json_add_bool(caps, "fork", true);
    csilk_json_add_bool(caps, "userInput", true);
    csilk_json_add_bool(caps, "approval", true);
    csilk_json_add_bool(caps, "elicitation", true);
    csilk_json_add_bool(caps, "localImage", true);
    csilk_json_add_bool(caps, "worktrees", true);
    csilk_json_add_bool(caps, "gitDiff", true);
    csilk_json_add_bool(caps, "checkpoints", true);
    csilk_json_add_bool(caps, "terminal", true);
    csilk_json_add_bool(caps, "githubPr", true);
    csilk_json_add_bool(caps, "skills", true);
    csilk_json_add_bool(caps, "plugins", true);
    csilk_json_add_bool(caps, "mcp", true);
    csilk_json_add_bool(caps, "execPolicy", true);
    csilk_json_add_bool(caps, "memories", true);
    csilk_json_add_bool(caps, "settings", true);
    csilk_json_add_bool(caps, "suggestions", true);
    csilk_json_add_bool(caps, "automations", true);
    csilk_json_add_bool(caps, "personality", true);
    csilk_json_add_bool(caps, "webSearch", true);
    csilk_json_add_object(res, "capabilities", caps);
    th_send_result(h, id_node, res);
}

static bool
dispatch_host_request(thread_host_t* h, const csilk_json_t* req)
{
    const csilk_json_t* id_node = csilk_json_get(req, "id");
    const char* method = csilk_json_get_string(req, "method");
    const csilk_json_t* params = csilk_json_get(req, "params");

    if (!method || !method[0]) {
        th_send_error(h, id_node, -32600, "missing method");
        return false;
    }
    if (strcmp(method, "initialize") == 0) {
        handle_initialize(h, id_node);
    } else if (strcmp(method, "shutdown") == 0) {
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        th_send_result(h, id_node, res);
        return true;
    } else if (strcmp(method, "workspace/hostInfo") == 0) {
        th_handle_host_info(h, id_node);
    } else if (strcmp(method, "workspace/project/list") == 0) {
        th_handle_project_list(h, id_node);
    } else if (strcmp(method, "workspace/project/add") == 0) {
        th_handle_project_add(h, id_node, params);
    } else if (strcmp(method, "workspace/project/rename") == 0) {
        th_handle_project_rename(h, id_node, params);
    } else if (strcmp(method, "workspace/project/touch") == 0) {
        th_handle_project_touch(h, id_node, params);
    } else if (strcmp(method, "workspace/project/remove") == 0) {
        th_handle_project_remove(h, id_node, params);
    } else if (strcmp(method, "workspace/threadMeta/get") == 0) {
        th_handle_meta_get(h, id_node, params);
    } else if (strcmp(method, "workspace/threadMeta/list") == 0) {
        th_handle_meta_list(h, id_node, params);
    } else if (strcmp(method, "workspace/threadMeta/set") == 0) {
        th_handle_meta_set(h, id_node, params);
    } else if (strcmp(method, "thread/list") == 0) {
        th_handle_thread_list(h, id_node, params);
    } else if (strcmp(method, "thread/start") == 0) {
        th_handle_thread_start(h, id_node, params);
    } else if (strcmp(method, "thread/read") == 0) {
        th_handle_thread_read(h, id_node, params);
    } else if (strcmp(method, "thread/resume") == 0) {
        th_handle_thread_resume(h, id_node, params);
    } else if (strcmp(method, "thread/fork") == 0) {
        th_handle_thread_fork(h, id_node, params);
    } else if (strcmp(method, "thread/name/set") == 0) {
        th_handle_thread_name_set(h, id_node, params);
    } else if (strcmp(method, "thread/archive") == 0) {
        th_handle_thread_archive(h, id_node, params, true);
    } else if (strcmp(method, "thread/unarchive") == 0) {
        th_handle_thread_archive(h, id_node, params, false);
    } else if (strcmp(method, "thread/delete") == 0) {
        th_handle_thread_delete(h, id_node, params);
    } else if (strncmp(method, "threadSection/", 14) == 0 ||
               strcmp(method, "thread/section/move") == 0) {
        th_handle_section_rpc(h, id_node, method, params);
    } else if (strcmp(method, "turn/start") == 0) {
        th_handle_turn_start(h, id_node, params);
    } else if (strcmp(method, "turn/steer") == 0) {
        th_handle_turn_steer(h, id_node, params);
    } else if (strcmp(method, "turn/interrupt") == 0 || strcmp(method, "turn/cancel") == 0) {
        th_handle_turn_cancel(h, id_node, params);
    } else if (strcmp(method, "approval/respond") == 0) {
        th_handle_approval_respond(h, id_node, params);
    } else if (strcmp(method, "input/respond") == 0) {
        th_handle_input_respond(h, id_node, params);
    } else if (strcmp(method, "elicitation/respond") == 0) {
        th_handle_elicitation_respond(h, id_node, params);
    } else if (th_dispatch_repo_request(h, id_node, method, params)) {
        return false;
    } else if (th_dispatch_ext_request(h, id_node, method, params)) {
        return false;
    } else {
        th_send_error(h, id_node, -32601, "method not found");
    }
    return false;
}

int
pico_app_server_run_thread_host(const app_host_opts_t* opts)
{
    (void)signal(SIGPIPE, SIG_IGN);
    int64_t idle_ms = 0;
    if (!parse_idle_timeout_ms(&idle_ms)) {
        return 1;
    }
    thread_host_t* h = (thread_host_t*)calloc(1, sizeof(*h));
    if (!h) {
        return 1;
    }
    if (opts) {
        h->opts = *opts;
    }
    h->idle_timeout_ms = idle_ms;
    h->transport_write_fd = -1;
    pthread_mutex_init(&h->lock, NULL);
    pthread_mutex_init(&h->stdout_lock, NULL);
    pthread_cond_init(&h->idle_cond, NULL);
    pthread_cond_init(&h->term_cond, NULL);
    pthread_cond_init(&h->sched_cond, NULL);

#ifdef __linux__
    ssize_t rl = readlink("/proc/self/exe", h->self_bin, sizeof(h->self_bin) - 1);
    if (rl > 0) {
        h->self_bin[rl] = '\0';
    }
#endif
    if (!h->self_bin[0] && h->opts.argv0 && h->opts.argv0[0]) {
        if (!realpath(h->opts.argv0, h->self_bin)) {
            snprintf(h->self_bin, sizeof(h->self_bin), "%s", h->opts.argv0);
        }
    }

    if (!pico_cfg_get_pico_home(h->pico_home, sizeof(h->pico_home)) ||
        snprintf(h->desktop_dir, sizeof(h->desktop_dir), "%s/desktop", h->pico_home) >= (int)sizeof(h->desktop_dir) ||
        !pico_cli_session_get_dir(h->sessions_dir, sizeof(h->sessions_dir))) {
        fprintf(stderr, "app-server --thread-host: failed to resolve host directories\n");
        pthread_cond_destroy(&h->term_cond);
        pthread_cond_destroy(&h->idle_cond);
        pthread_mutex_destroy(&h->stdout_lock);
        pthread_mutex_destroy(&h->lock);
        free(h);
        return 1;
    }

    coding_plugin_hook_trust_ensure_migrated(h->pico_home);
    if (th_catalog_load(h) != 0) {
        th_catalog_free(h);
        pthread_cond_destroy(&h->sched_cond);
        pthread_cond_destroy(&h->term_cond);
        pthread_cond_destroy(&h->idle_cond);
        pthread_mutex_destroy(&h->stdout_lock);
        pthread_mutex_destroy(&h->lock);
        free(h);
        return 1;
    }

    int listen_fd = -1, client_fd = -1;
    const char* unix_sock = NULL;
    FILE* in_fp = stdin;
    if (h->opts.listen_url && strncmp(h->opts.listen_url, "unix://", 7) == 0) {
        unix_sock = h->opts.listen_url + 7;
        listen_fd = app_srv_listen_unix(unix_sock);
        if (listen_fd < 0 || (client_fd = accept(listen_fd, NULL, NULL)) < 0) goto cleanup;
        h->transport_write_fd = client_fd;
        int dfd = dup(client_fd);
        in_fp = (dfd >= 0) ? fdopen(dfd, "r") : NULL;
        if (!in_fp) { if (dfd >= 0) close(dfd); goto cleanup; }
    } else if (h->opts.listen_url && strncmp(h->opts.listen_url, "ws://", 5) == 0) {
        int ws_port = 0;
        listen_fd = app_srv_listen_ws(h->opts.listen_url + 5, &ws_port);
        if (listen_fd < 0 || (client_fd = app_srv_ws_accept_handshake(listen_fd)) < 0) goto cleanup;
        h->transport_write_fd = client_fd;
        h->transport_is_ws = true;
    }

    if (pthread_create(&h->idle_thread, NULL, th_idle_eviction_main, h) == 0) {
        h->idle_thread_started = true;
    }
    if (th_automation_catalog_load(h) == 0 &&
        pthread_create(&h->scheduler_thread, NULL, th_scheduler_main, h) == 0) {
        h->scheduler_started = true;
    }

    char* line = NULL;
    size_t cap = 0;
    for (;;) {
        size_t len = 0;
        if (h->transport_is_ws) {
            free(line);
            line = NULL;
            if (app_srv_ws_read_text(client_fd, &h->stdout_lock, &line, &len) <= 0) break;
        } else {
            if (getline(&line, &cap, in_fp) < 0) break;
            len = strlen(line);
        }
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0) continue;
        csilk_json_t* req = csilk_json_parse(line);
        if (!req || !csilk_json_is_object(req)) {
            th_send_error(h, NULL, -32700, "parse error");
            csilk_json_free(req);
            continue;
        }
        bool stop = dispatch_host_request(h, req);
        csilk_json_free(req);
        if (stop) break;
    }
    free(line);

cleanup:
    pthread_mutex_lock(&h->lock);
    h->shutdown_requested = true;
    pthread_cond_broadcast(&h->idle_cond);
    pthread_cond_broadcast(&h->term_cond);
    pthread_cond_broadcast(&h->sched_cond);
    pthread_mutex_unlock(&h->lock);
    if (h->scheduler_started) {
        (void)pthread_join(h->scheduler_thread, NULL);
        h->scheduler_started = false;
    }
    if (h->idle_thread_started) {
        (void)pthread_join(h->idle_thread, NULL);
        h->idle_thread_started = false;
    }
    th_terminal_stop_all(h);
    th_worker_stop_all(h, APP_HOST_WORKER_STOP_TO_MS);
    if (h->automations_loaded) {
        th_automation_catalog_shutdown(h);
    }
    pthread_mutex_lock(&h->lock);
    (void)th_catalog_save_projects(h);
    (void)th_catalog_save_entries(h);
    pthread_mutex_unlock(&h->lock);

    if (in_fp && in_fp != stdin) fclose(in_fp);
    if (client_fd >= 0) close(client_fd);
    if (listen_fd >= 0) close(listen_fd);
    if (unix_sock) (void)unlink(unix_sock);
    th_catalog_free(h);
    th_automation_catalog_free(h);
    pthread_cond_destroy(&h->sched_cond);
    pthread_cond_destroy(&h->term_cond);
    pthread_cond_destroy(&h->idle_cond);
    pthread_mutex_destroy(&h->stdout_lock);
    pthread_mutex_destroy(&h->lock);
    free(h);
    return 0;
}

#include "cli/app_server/app_server_priv.h"
#include "cli/app_server/app_server_rpc.h"
#include "cli/app_server/app_server_startup_priv.h"
#include "cli/app_server/host/thread_host_priv.h"
#include "cli/exec/coding_cli.h"
#include "cli/config/coding_config.h"
#include "cli/config/coding_config_priv.h"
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
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* Turn worker callbacks                                                      */
/* -------------------------------------------------------------------------- */

const char*
app_srv_effective_sandbox_backend(ai_sandbox_mode_t sb)
{
    return coding_sandbox_effective_backend_name(sb);
}

void
app_srv_emit_session_compacted(app_server_t* srv,
                       const char*   session_id,
                       const char*   trigger,
                       const char*   strategy,
                       size_t        msgs_compacted,
                       size_t        tok_before,
                       size_t        tok_after,
                       const char*   summary)
{
    int ctx_win = 128000;
    int last_pt = 0;
    pthread_mutex_lock(&srv->state_lock);
    ctx_win = coding_compact_resolve_context_window_for_model(
        srv->coding_cfg.context_window, srv->coding_cfg.model);
    last_pt = srv->last_prompt_tokens;
    pthread_mutex_unlock(&srv->state_lock);

    size_t eff_tok = coding_compact_effective_context_tokens(tok_after, last_pt);
    int    ctx_pct = (int)((eff_tok * 100) / (size_t)ctx_win);
    if (ctx_pct > 100) {
        ctx_pct = 100;
    }

    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "session_id", (session_id && session_id[0]) ? session_id : "default");
    csilk_json_add_string(p, "trigger", (trigger && trigger[0]) ? trigger : "manual");
    csilk_json_add_string(p, "strategy", (strategy && strategy[0]) ? strategy : "heuristic");
    csilk_json_add_int(p, "messages_compacted", (int64_t)msgs_compacted);
    csilk_json_add_int(p, "tokens_before", (int64_t)tok_before);
    csilk_json_add_int(p, "tokens_after", (int64_t)tok_after);
    csilk_json_add_int(p, "context_tokens", (int64_t)eff_tok);
    csilk_json_add_int(p, "context_window", ctx_win);
    csilk_json_add_int(p, "context_pct", ctx_pct);
    if (summary && summary[0]) {
        csilk_json_add_string(p, "summary", summary);
    }
    app_srv_send_notification(srv, "session/compacted", p);
}

int
pico_app_server_run(int argc, char** argv)
{
    if (argc > 0) {
        if (strcmp(argv[0], "generate-json-schema") == 0) {
            return app_srv_run_generate_json_schema(argc - 1, argv + 1);
        }
        if (strcmp(argv[0], "generate-ts") == 0) {
            return app_srv_run_generate_ts(argc - 1, argv + 1);
        }
    }

    app_srv_opts_t opts;
    int parse_rc = app_srv_parse_args(argc, argv, &opts);
    if (parse_rc != 0) {
        return (parse_rc > 0) ? 0 : 1;
    }
    const char*          cwd = opts.cwd;
    const char*          profile = opts.profile;
    const char*          extra_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t               extra_cnt = opts.extra_cnt;
    memcpy(extra_dirs, opts.extra_dirs, extra_cnt * sizeof(extra_dirs[0]));
    bool                 has_sb = opts.has_sb;
    bool                 has_ap = opts.has_ap;
    ai_sandbox_mode_t    sandbox = opts.sandbox;
    ai_approval_policy_t approval = opts.approval;
    const char*          config_path = opts.config_path;
    const char*          listen_url = opts.listen_url;
    bool                 strict_config = opts.strict_config;
    bool                 ignore_user_config = opts.ignore_user_config;
    bool                 ignore_rules = opts.ignore_rules;
    bool                 thread_host = opts.thread_host;

    if (thread_host) {
        app_host_opts_t hopts = {
            .argv0 = NULL,
            .default_cwd = cwd,
            .profile = profile,
            .config_path = config_path,
            .listen_url = listen_url,
            .has_sandbox = has_sb,
            .has_approval = has_ap,
            .default_sandbox = sandbox,
            .default_approval = approval,
            .strict_config = strict_config,
            .ignore_user_config = ignore_user_config,
            .ignore_rules = ignore_rules,
        };
        return pico_app_server_run_thread_host(&hopts);
    }

    pico_coding_config_load_opts_t load_opts = {
        .strict = strict_config,
        .ignore_user_config = ignore_user_config,
        .ignore_rules = ignore_rules,
    };
    pico_coding_config_set_default_load_opts(&load_opts);

    char ws_real[PATH_MAX];
    if (!realpath(cwd, ws_real)) {
        fprintf(stderr, "app-server: invalid workspace directory: %s\n", cwd);
        return 1;
    }

    char err_buf[256] = {0};
    if (pico_local_runtime_init(config_path, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "app-server: runtime init failed: %s\n", err_buf);
        return 1;
    }

    app_server_t* srv_ptr = (app_server_t*)calloc(1, sizeof(*srv_ptr));
    if (!srv_ptr) {
        fprintf(stderr, "app-server: out of memory\n");
        pico_local_runtime_shutdown();
        return 1;
    }
    atomic_init(&srv_ptr->ref_count, 1);
    #define srv (*srv_ptr)
    srv.fs_inotify_fd = -1;
    srv.strict_config = strict_config;
    srv.ignore_user_config = ignore_user_config;
    srv.ignore_rules = ignore_rules;
    pthread_mutex_init(&srv.stdout_lock, NULL);
    pthread_mutex_init(&srv.state_lock, NULL);
    pthread_cond_init(&srv.approval_cond, NULL);
    pthread_cond_init(&srv.rpc_workers_cond, NULL);
    pico_cli_session_generate_id(srv.session_id, sizeof(srv.session_id));
    snprintf(srv.workspace_root, sizeof(srv.workspace_root), "%s", ws_real);
    if (pico_coding_config_load_ex(ws_real, profile, &load_opts, &srv.coding_cfg, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "app-server: config error: %s\n", err_buf[0] ? err_buf : "invalid config");
        app_srv_release(srv_ptr);
        pico_local_runtime_shutdown();
        return 1;
    }
    app_srv_startup_apply_coding_config(srv_ptr, profile);
    srv.sandbox = has_sb ? sandbox : (srv.coding_cfg.has_sandbox ? srv.coding_cfg.sandbox : sandbox);
    srv.approval = has_ap ? approval : (srv.coding_cfg.has_approval ? srv.coding_cfg.approval : approval);
    srv.enable_web_search = srv.coding_cfg.has_web_search ? srv.coding_cfg.web_search : false;
    /* Declared before the first `goto startup_fail` so the cleanup label never
     * sees these locals with indeterminate values (jumping over an initializer
     * skips it, leaving the object uninitialized). */
    int                         listen_fd = -1;
    int                         client_fd = -1;
    const char*                 unix_sock_path = NULL;
    FILE*                       in_fp = stdin;
    if (!app_srv_startup_enforce_requirements(srv_ptr, has_sb, has_ap, err_buf, sizeof(err_buf))) {
        goto startup_fail;
    }
    pico_undo_stack_init(&srv.undo_stack);
    for (size_t i = 0; i < srv.coding_cfg.extra_writable_dir_count && srv.extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        snprintf(srv.extra_writable_dirs[srv.extra_writable_dir_count++], PATH_MAX, "%s", srv.coding_cfg.extra_writable_dirs[i]);
    }
    for (size_t i = 0; i < extra_cnt && srv.extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        snprintf(srv.extra_writable_dirs[srv.extra_writable_dir_count++], PATH_MAX, "%s", extra_dirs[i]);
    }
    srv.history = csilk_json_array();
    ai_approval_session_cache_init(&srv.approval_cache);

    if (listen_url && strncmp(listen_url, "unix://", 7) == 0) {
        unix_sock_path = listen_url + 7;
        listen_fd = app_srv_listen_unix(unix_sock_path);
        if (listen_fd < 0) {
            fprintf(stderr, "app-server: failed to listen on %s\n", listen_url);
            goto startup_fail;
        }
        client_fd = accept(listen_fd, NULL, NULL);
        if (client_fd < 0) {
            goto startup_fail;
        }
        srv.transport_write_fd = client_fd;
        int dup_fd = dup(client_fd);
        in_fp = (dup_fd >= 0) ? fdopen(dup_fd, "r") : NULL;
        if (!in_fp) {
            if (dup_fd >= 0) {
                close(dup_fd);
            }
            goto startup_fail;
        }
    } else if (listen_url && strncmp(listen_url, "ws://", 5) == 0) {
        int ws_port = 0;
        listen_fd = app_srv_listen_ws(listen_url + 5, &ws_port);
        if (listen_fd < 0) {
            fprintf(stderr, "app-server: failed to listen on %s\n", listen_url);
            goto startup_fail;
        }
        client_fd = app_srv_ws_accept_handshake(listen_fd);
        if (client_fd < 0) {
            goto startup_fail;
        }
        srv.transport_write_fd = client_fd;
        srv.transport_is_ws = true;
    }

    char*  line = NULL;
    size_t cap = 0;
    for (;;) {
        size_t len = 0;
        if (srv.transport_is_ws) {
            free(line);
            line = NULL;
            int wr = app_srv_ws_read_text(client_fd, &srv.stdout_lock, &line, &len);
            if (wr <= 0) {
                break;
            }
        } else {
            if (getline(&line, &cap, in_fp) < 0) {
                break;
            }
            len = strlen(line);
        }
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0) {
            continue;
        }
        csilk_json_t* req = csilk_json_parse(line);
        if (!req || !csilk_json_is_object(req)) {
            app_srv_send_error_with_id(&srv, NULL, -32700, "parse error");
            csilk_json_free(req);
            continue;
        }
        bool should_stop = app_srv_dispatch_request(&srv, req);
        csilk_json_free(req);
        if (should_stop) {
            break;
        }
    }

    free(line);
    pthread_mutex_lock(&srv.state_lock);
    srv.shutdown_requested = true;
    srv.turn_cancel = true;
    pthread_cond_broadcast(&srv.approval_cond);
    pthread_mutex_unlock(&srv.state_lock);

    for (int i = 0; i < 40; i++) {
        pthread_mutex_lock(&srv.state_lock);
        bool running = srv.turn_running;
        pthread_mutex_unlock(&srv.state_lock);
        if (!running) {
            break;
        }
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 50000000L};
        nanosleep(&ts, NULL);
    }

    {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += 5;
        pthread_mutex_lock(&srv.state_lock);
        while (srv.active_rpc_workers > 0) {
            if (pthread_cond_timedwait(&srv.rpc_workers_cond, &srv.state_lock, &deadline) == ETIMEDOUT) {
                break;
            }
        }
        pthread_mutex_unlock(&srv.state_lock);
    }

    coding_hooks_run_session_end(srv.workspace_root, srv.session_id, "shutdown");
    coding_local_mcp_set_elicitation_handler(NULL, NULL);
    app_srv_fs_watches_shutdown(&srv);
    coding_subagent_set_event_callback(NULL, NULL);
    coding_subagent_shutdown_all();
    if (in_fp && in_fp != stdin) {
        fclose(in_fp);
    }
    pthread_mutex_lock(&srv.stdout_lock);
    srv.transport_write_fd = -1;
    srv.transport_is_ws = false;
    pthread_mutex_unlock(&srv.stdout_lock);
    if (client_fd >= 0) {
        close(client_fd);
    }
    if (listen_fd >= 0) {
        close(listen_fd);
    }
    if (unix_sock_path) {
        (void)unlink(unix_sock_path);
    }
    #undef srv
    bool all_workers_exited = (atomic_load(&srv_ptr->ref_count) == 1);
    app_srv_release(srv_ptr);
    if (all_workers_exited) {
        pico_local_runtime_shutdown();
    }
    return 0;

startup_fail:
    coding_local_mcp_set_elicitation_handler(NULL, NULL);
    coding_subagent_set_event_callback(NULL, NULL);
    if (in_fp && in_fp != stdin) {
        fclose(in_fp);
    }
    if (client_fd >= 0) {
        close(client_fd);
    }
    if (listen_fd >= 0) {
        close(listen_fd);
    }
    if (unix_sock_path) {
        (void)unlink(unix_sock_path);
    }
    app_srv_release(srv_ptr);
    pico_local_runtime_shutdown();
    return 1;
}

#include "cli/app_server/app_server_priv.h"
#include "cli/app_server/app_server_rpc.h"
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

    const char*          cwd = ".";
    const char*          profile = NULL;
    const char*          extra_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t               extra_cnt = 0;
    bool                 has_sb = false;
    bool                 has_ap = false;
    ai_sandbox_mode_t    sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    ai_approval_policy_t approval = AI_APPROVAL_ON_REQUEST;
    const char*          config_path = NULL;
    const char*          listen_url = NULL;
    bool                 strict_config = false;
    bool                 ignore_user_config = false;
    bool                 ignore_rules = false;
    bool                 thread_host = false;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: pico-agent app-server [OPTIONS] [COMMAND]\n"
                   "Commands:\n"
                   "  generate-json-schema --out <DIR>   Export JSON Schema v2 bundle\n"
                   "  generate-ts --out <DIR>            Export TypeScript v2 bindings\n"
                   "Options:\n"
                   "  --thread-host                      Run unified multi-project/thread host mode\n"
                   "  --cwd, -C <dir>                    Workspace directory\n"
                   "  --add-dir <dir>                    Extra writable directory\n"
                   "  --profile, -p <name>               Config profile\n"
                   "  --sandbox <mode>                   read-only|workspace-write|danger-full-access\n"
                   "  --approval <policy>                on-request|on-failure|never\n"
                   "  --approve-for-me                   Auto-approve inside workspace-write sandbox\n"
                   "  --strict-config                    Fail on invalid or unknown config fields\n"
                   "  --ignore-user-config               Do not load user config files\n"
                   "  --ignore-rules                     Do not load execpolicy .rules files\n"
                   "  --listen <url>                     stdio:// (default), unix://PATH, or ws://127.0.0.1:PORT\n"
                   "  --stdio                            Use stdio transport\n"
                   "  --config <path>                    Explicit ai.json path\n");
            return 0;
        } else if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
            cwd = argv[++i];
        } else if (strcmp(argv[i], "--add-dir") == 0 && i + 1 < argc) {
            if (extra_cnt < AI_MAX_EXTRA_WRITABLE_DIRS) {
                extra_dirs[extra_cnt++] = argv[++i];
            } else {
                i++;
            }
        } else if ((strcmp(argv[i], "--profile") == 0 || strcmp(argv[i], "-p") == 0) && i + 1 < argc) {
            profile = argv[++i];
        } else if (strcmp(argv[i], "--sandbox") == 0 && i + 1 < argc) {
            sandbox = ai_sandbox_mode_from_string(argv[++i]);
            has_sb = true;
        } else if (strcmp(argv[i], "--approval") == 0 && i + 1 < argc) {
            approval = ai_approval_policy_from_string(argv[++i]);
            has_ap = true;
        } else if (strcmp(argv[i], "--approve-for-me") == 0) {
            approval = AI_APPROVAL_NEVER;
            has_ap = true;
            if (!has_sb) {
                sandbox = AI_SANDBOX_WORKSPACE_WRITE;
                has_sb = true;
            }
        } else if (strcmp(argv[i], "--strict-config") == 0) {
            strict_config = true;
        } else if (strcmp(argv[i], "--ignore-user-config") == 0) {
            ignore_user_config = true;
        } else if (strcmp(argv[i], "--ignore-rules") == 0) {
            ignore_rules = true;
        } else if (strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
            listen_url = argv[++i];
        } else if (strcmp(argv[i], "--stdio") == 0) {
            listen_url = "stdio://";
        } else if (strcmp(argv[i], "--thread-host") == 0) {
            thread_host = true;
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            config_path = argv[++i];
        }
    }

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
    coding_exec_policy_set_rules(srv.coding_cfg.exec_rules, srv.coding_cfg.exec_rule_count);
    coding_shell_env_policy_set(&srv.coding_cfg.env_policy);
    coding_hooks_set(&srv.coding_cfg.hooks);
    /* Thinking is ON by default; config (thinking=false) still overrides. */
    if (!srv.coding_cfg.has_thinking) {
        srv.coding_cfg.has_thinking = true;
        srv.coding_cfg.enable_thinking = true;
    }
    if (srv.coding_cfg.has_hooks_enabled) {
        coding_hooks_set_enabled(srv.coding_cfg.hooks_enabled);
    }
    if (srv.coding_cfg.has_mcp_pool) {
        coding_local_mcp_set_pool_enabled(srv.coding_cfg.mcp_pool);
    }
    if (srv.coding_cfg.has_mcp_lazy_startup) {
        coding_local_mcp_set_lazy_startup(srv.coding_cfg.mcp_lazy_startup);
    }
    pico_coding_config_apply_lsp_runtime(&srv.coding_cfg);
    coding_local_mcp_set_elicitation_handler(app_srv_mcp_elicitation_cb, &srv);
    coding_subagent_set_limits(srv.coding_cfg.subagent_max_concurrent,
                               srv.coding_cfg.subagent_max_depth,
                               srv.coding_cfg.subagent_default_max_turns);
    coding_subagent_set_job_max_runtime(srv.coding_cfg.subagent_job_max_runtime_sec);
    coding_subagent_set_auto_mode(srv.coding_cfg.has_subagent_auto_mode
                                      ? coding_subagent_auto_mode_from_string(srv.coding_cfg.subagent_auto_mode)
                                      : CODING_SUBAGENT_AUTO_BALANCED);
    coding_subagent_set_event_callback(app_srv_on_subagent_event, &srv);
    coding_context_set_overrides(srv.coding_cfg.personality,
                                 srv.coding_cfg.developer_instructions,
                                 srv.coding_cfg.model_instructions_file);
    coding_sandbox_set_default_network_access(srv.coding_cfg.has_sandbox_network
                                                  ? srv.coding_cfg.sandbox_network_access
                                                  : false);
    coding_context_set_doc_config((size_t)(srv.coding_cfg.project_doc_max_bytes > 0
                                               ? srv.coding_cfg.project_doc_max_bytes
                                               : 0),
                                  srv.coding_cfg.project_doc_fallback_filenames,
                                  srv.coding_cfg.project_doc_fallback_count);
    coding_context_set_verbosity(srv.coding_cfg.model_verbosity);
    coding_context_set_model_wire_opts(srv.coding_cfg.service_tier,
                                       srv.coding_cfg.model_reasoning_summary);
    coding_context_set_memories_config(
        srv.coding_cfg.has_memories_enabled ? srv.coding_cfg.memories_enabled : true,
        srv.coding_cfg.memories_max_bytes);
    pico_coding_config_apply_otel(&srv.coding_cfg);
    if (srv.coding_cfg.web_search_mode[0]) {
        ai_web_search_set_mode(srv.coding_cfg.web_search_mode);
    }
    if (profile && profile[0]) {
        snprintf(srv.profile, sizeof(srv.profile), "%s", profile);
    }
    srv.sandbox = has_sb ? sandbox : (srv.coding_cfg.has_sandbox ? srv.coding_cfg.sandbox : sandbox);
    srv.approval = has_ap ? approval : (srv.coding_cfg.has_approval ? srv.coding_cfg.approval : approval);
    srv.enable_web_search = srv.coding_cfg.has_web_search ? srv.coding_cfg.web_search : false;
    int                         listen_fd = -1;
    int                         client_fd = -1;
    const char*                 unix_sock_path = NULL;
    FILE*                       in_fp = stdin;
    {
        pico_config_requirements_t* reqs =
            (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
        if (reqs) {
            if (pico_coding_requirements_load(reqs, strict_config, err_buf, sizeof(err_buf)) != 0) {
                fprintf(stderr, "app-server: requirements error: %s\n", err_buf[0] ? err_buf : "invalid requirements");
                free(reqs);
                goto startup_fail;
            }
            if (reqs->loaded) {
                if (!pico_coding_requirements_allows_sandbox(reqs, srv.sandbox)) {
                    if (has_sb) {
                        fprintf(stderr,
                                "app-server: sandbox mode '%s' is disallowed by requirements (%s)\n",
                                ai_sandbox_mode_to_string(srv.sandbox),
                                reqs->source_path);
                        free(reqs);
                        goto startup_fail;
                    }
                    srv.sandbox = pico_coding_requirements_clamp_sandbox(reqs, srv.sandbox, NULL);
                }
                if (!pico_coding_requirements_allows_approval(reqs, srv.approval)) {
                    if (has_ap) {
                        fprintf(stderr,
                                "app-server: approval policy '%s' is disallowed by requirements (%s)\n",
                                ai_approval_policy_to_string(srv.approval),
                                reqs->source_path);
                        free(reqs);
                        goto startup_fail;
                    }
                    srv.approval = pico_coding_requirements_clamp_approval(reqs, srv.approval, NULL);
                }
                const char* ws_m = srv.enable_web_search
                                       ? (strcmp(srv.coding_cfg.web_search_mode, "cached") == 0
                                              ? "cached"
                                              : "live")
                                       : "disabled";
                if (!pico_coding_requirements_allows_web_search(reqs, ws_m)) {
                    char next_wm[16] = {0};
                    pico_coding_requirements_clamp_web_search(reqs, ws_m, next_wm, sizeof(next_wm), NULL);
                    snprintf(srv.coding_cfg.web_search_mode, sizeof(srv.coding_cfg.web_search_mode), "%s", next_wm);
                    srv.enable_web_search = (strcmp(next_wm, "disabled") != 0);
                    ai_web_search_set_mode(next_wm);
                }
            }
            free(reqs);
        }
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

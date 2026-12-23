#include "cli/app_server_priv.h"
#include "cli/coding_cli.h"
#include "cli/coding_config.h"
#include "cli/coding_config_priv.h"
#include "cli/coding_session.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/coding_bg_proc.h"
#include "services/ai/coding/coding_compact.h"
#include "services/ai/coding/coding_context.h"
#include "services/ai/coding/coding_hooks.h"
#include "services/ai/coding/coding_image.h"
#include "services/ai/coding/coding_local_mcp.h"
#include "services/ai/coding/coding_prompts.h"
#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/coding/coding_skills.h"
#include "services/ai/coding/coding_subagent.h"
#include "services/ai/coding/coding_types.h"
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

static void
write_raw_line_locked(app_server_t* srv, const char* s, size_t len)
{
    if (srv->transport_is_ws && srv->transport_write_fd > 0) {
        (void)app_srv_ws_send_text(srv->transport_write_fd, s, len);
    } else if (srv->transport_write_fd > 0) {
        size_t off = 0;
        while (off < len) {
            ssize_t w = write(srv->transport_write_fd, s + off, len - off);
            if (w <= 0) {
                break;
            }
            off += (size_t)w;
        }
        ssize_t nl_w = write(srv->transport_write_fd, "\n", 1);
        (void)nl_w;
    } else {
        fwrite(s, 1, len, stdout);
        fputc('\n', stdout);
        fflush(stdout);
    }
}

static void
write_json_line(app_server_t* srv, csilk_json_t* obj)
{
    size_t len = 0;
    char*  s = csilk_json_serialize(obj, &len);
    if (!s) {
        const csilk_json_t* id_node = obj ? csilk_json_get(obj, "id") : NULL;
        if (id_node) {
            char fallback[256];
            if (csilk_json_is_number(id_node)) {
                snprintf(fallback, sizeof(fallback),
                         "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":-32000,\"message\":\"response serialization failed\"}}",
                         (long long)csilk_json_as_int64(id_node, 0));
            } else {
                snprintf(fallback, sizeof(fallback),
                         "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32000,\"message\":\"response serialization failed (payload too large)\"}}");
            }
            pthread_mutex_lock(&srv->stdout_lock);
            write_raw_line_locked(srv, fallback, strlen(fallback));
            pthread_mutex_unlock(&srv->stdout_lock);
        }
        return;
    }
    pthread_mutex_lock(&srv->stdout_lock);
    write_raw_line_locked(srv, s, len);
    pthread_mutex_unlock(&srv->stdout_lock);
    free(s);
}

void
app_srv_send_notification(app_server_t* srv, const char* method, csilk_json_t* params)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    csilk_json_add_string(msg, "method", method);
    if (params) {
        csilk_json_add_object(msg, "params", params);
    }
    write_json_line(srv, msg);
    csilk_json_free(msg);
}

void
app_srv_send_result_with_id(app_server_t* srv, const csilk_json_t* id_node, csilk_json_t* result)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    if (id_node) {
        if (csilk_json_is_number(id_node)) {
            csilk_json_add_number(msg, "id", csilk_json_number_value(id_node));
        } else if (csilk_json_is_string(id_node)) {
            csilk_json_add_string(msg, "id", csilk_json_string_value(id_node));
        } else {
            csilk_json_add_null(msg, "id");
        }
    } else {
        csilk_json_add_null(msg, "id");
    }
    if (result) {
        csilk_json_add_object(msg, "result", result);
    } else {
        csilk_json_add_object(msg, "result", csilk_json_object());
    }
    write_json_line(srv, msg);
    csilk_json_free(msg);
}

void
app_srv_send_error_with_id(app_server_t* srv, const csilk_json_t* id_node, int code, const char* message)
{
    csilk_json_t* msg = csilk_json_object();
    csilk_json_add_string(msg, "jsonrpc", "2.0");
    if (id_node) {
        if (csilk_json_is_number(id_node)) {
            csilk_json_add_number(msg, "id", csilk_json_number_value(id_node));
        } else if (csilk_json_is_string(id_node)) {
            csilk_json_add_string(msg, "id", csilk_json_string_value(id_node));
        } else {
            csilk_json_add_null(msg, "id");
        }
    } else {
        csilk_json_add_null(msg, "id");
    }
    csilk_json_t* err = csilk_json_object();
    csilk_json_add_number(err, "code", (double)code);
    csilk_json_add_string(err, "message", message ? message : "error");
    csilk_json_add_object(msg, "error", err);
    write_json_line(srv, msg);
    csilk_json_free(msg);
}

/* -------------------------------------------------------------------------- */
/* Turn worker callbacks                                                      */
/* -------------------------------------------------------------------------- */

const char*
app_srv_effective_sandbox_backend(ai_sandbox_mode_t sb)
{
    if (sb == AI_SANDBOX_DANGER_FULL_ACCESS) {
        return "danger-full-access";
    }
    if (coding_bwrap_available()) {
        return "bwrap";
    }
    if (coding_landlock_available()) {
        return "landlock";
    }
    return "direct";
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
    csilk_json_add_number(p, "messages_compacted", (double)msgs_compacted);
    csilk_json_add_number(p, "tokens_before", (double)tok_before);
    csilk_json_add_number(p, "tokens_after", (double)tok_after);
    csilk_json_add_number(p, "context_tokens", (double)eff_tok);
    csilk_json_add_int(p, "context_window", ctx_win);
    csilk_json_add_int(p, "context_pct", ctx_pct);
    if (summary && summary[0]) {
        csilk_json_add_string(p, "summary", summary);
    }
    app_srv_send_notification(srv, "session/compacted", p);
}

typedef enum {
    RPC_ASYNC_COMMAND_EXEC = 0,
    RPC_ASYNC_SESSION_COMPACT,
    RPC_ASYNC_MCP_TEST,
    RPC_ASYNC_MCP_TOOL_CALL,
    RPC_ASYNC_MCP_RESOURCE_READ,
    RPC_ASYNC_GIT_DIFF,
    RPC_ASYNC_DOCTOR_RUN
} rpc_async_kind_t;

typedef struct {
    app_server_t*    srv;
    csilk_json_t*    id_copy;
    csilk_json_t*    params_copy;
    rpc_async_kind_t kind;
} rpc_async_job_t;

static void*
rpc_async_worker(void* arg)
{
    rpc_async_job_t* job = (rpc_async_job_t*)arg;
    app_server_t*    srv = job->srv;
    switch (job->kind) {
    case RPC_ASYNC_COMMAND_EXEC:
        app_srv_handle_command_exec(srv, job->id_copy, job->params_copy);
        break;
    case RPC_ASYNC_SESSION_COMPACT:
        app_srv_handle_session_compact(srv, job->id_copy, job->params_copy);
        break;
    case RPC_ASYNC_MCP_TEST:
        app_srv_handle_mcp_test(srv, job->id_copy, job->params_copy);
        break;
    case RPC_ASYNC_MCP_TOOL_CALL:
        app_srv_handle_mcp_server_tool_call(srv, job->id_copy, job->params_copy);
        break;
    case RPC_ASYNC_MCP_RESOURCE_READ:
        app_srv_handle_mcp_server_resource_read(srv, job->id_copy, job->params_copy);
        break;
    case RPC_ASYNC_GIT_DIFF:
        app_srv_handle_git_diff(srv, job->id_copy);
        break;
    case RPC_ASYNC_DOCTOR_RUN:
        app_srv_handle_doctor_run(srv, job->id_copy);
        break;
    }
    csilk_json_free(job->id_copy);
    csilk_json_free(job->params_copy);
    free(job);

    pthread_mutex_lock(&srv->state_lock);
    if (srv->active_rpc_workers > 0) {
        srv->active_rpc_workers--;
    }
    if (srv->active_rpc_workers == 0) {
        pthread_cond_broadcast(&srv->rpc_workers_cond);
    }
    pthread_mutex_unlock(&srv->state_lock);
    return NULL;
}

static void
spawn_async_rpc(app_server_t*       srv,
                const csilk_json_t* id_node,
                const csilk_json_t* params,
                rpc_async_kind_t    kind)
{
    rpc_async_job_t* job = (rpc_async_job_t*)calloc(1, sizeof(*job));
    if (!job) {
        app_srv_send_error_with_id(srv, id_node, -32000, "out of memory");
        return;
    }
    job->srv = srv;
    job->id_copy = id_node ? csilk_json_copy(id_node) : NULL;
    job->params_copy = params ? csilk_json_copy(params) : NULL;
    job->kind = kind;

    pthread_mutex_lock(&srv->state_lock);
    srv->active_rpc_workers++;
    pthread_t th;
    if (pthread_create(&th, NULL, rpc_async_worker, job) != 0) {
        srv->active_rpc_workers--;
        if (srv->active_rpc_workers == 0) {
            pthread_cond_broadcast(&srv->rpc_workers_cond);
        }
        pthread_mutex_unlock(&srv->state_lock);
        csilk_json_free(job->id_copy);
        csilk_json_free(job->params_copy);
        free(job);
        app_srv_send_error_with_id(srv, id_node, -32000, "failed to start rpc worker");
        return;
    }
    pthread_detach(th);
    pthread_mutex_unlock(&srv->state_lock);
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

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: pico-agent app-server [OPTIONS] [COMMAND]\n"
                   "Commands:\n"
                   "  generate-json-schema --out <DIR>   Export JSON Schema v2 bundle\n"
                   "  generate-ts --out <DIR>            Export TypeScript v2 bindings\n"
                   "Options:\n"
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
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            config_path = argv[++i];
        }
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

    app_server_t srv;
    memset(&srv, 0, sizeof(srv));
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
        pico_local_runtime_shutdown();
        return 1;
    }
    coding_exec_policy_set_rules(srv.coding_cfg.exec_rules, srv.coding_cfg.exec_rule_count);
    coding_shell_env_policy_set(&srv.coding_cfg.env_policy);
    coding_hooks_set(&srv.coding_cfg.hooks);
    if (srv.coding_cfg.has_hooks_enabled) {
        coding_hooks_set_enabled(srv.coding_cfg.hooks_enabled);
    }
    if (srv.coding_cfg.has_mcp_pool) {
        coding_local_mcp_set_pool_enabled(srv.coding_cfg.mcp_pool);
    }
    if (srv.coding_cfg.has_mcp_lazy_startup) {
        coding_local_mcp_set_lazy_startup(srv.coding_cfg.mcp_lazy_startup);
    }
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
    {
        pico_config_requirements_t* reqs =
            (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
        if (reqs) {
            if (pico_coding_requirements_load(reqs, strict_config, err_buf, sizeof(err_buf)) != 0) {
                fprintf(stderr, "app-server: requirements error: %s\n", err_buf[0] ? err_buf : "invalid requirements");
                free(reqs);
                pico_local_runtime_shutdown();
                return 1;
            }
            if (reqs->loaded) {
                if (!pico_coding_requirements_allows_sandbox(reqs, srv.sandbox)) {
                    if (has_sb) {
                        fprintf(stderr,
                                "app-server: sandbox mode '%s' is disallowed by requirements (%s)\n",
                                ai_sandbox_mode_to_string(srv.sandbox),
                                reqs->source_path);
                        free(reqs);
                        pico_local_runtime_shutdown();
                        return 1;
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
                        pico_local_runtime_shutdown();
                        return 1;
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

    int         listen_fd = -1;
    int         client_fd = -1;
    const char* unix_sock_path = NULL;
    FILE*       in_fp = stdin;
    if (listen_url && strncmp(listen_url, "unix://", 7) == 0) {
        unix_sock_path = listen_url + 7;
        listen_fd = app_srv_listen_unix(unix_sock_path);
        if (listen_fd < 0) {
            fprintf(stderr, "app-server: failed to listen on %s\n", listen_url);
            pico_local_runtime_shutdown();
            return 1;
        }
        client_fd = accept(listen_fd, NULL, NULL);
        if (client_fd < 0) {
            close(listen_fd);
            (void)unlink(unix_sock_path);
            pico_local_runtime_shutdown();
            return 1;
        }
        srv.transport_write_fd = client_fd;
        in_fp = fdopen(dup(client_fd), "r");
        if (!in_fp) {
            close(client_fd);
            close(listen_fd);
            (void)unlink(unix_sock_path);
            pico_local_runtime_shutdown();
            return 1;
        }
    } else if (listen_url && strncmp(listen_url, "ws://", 5) == 0) {
        int ws_port = 0;
        listen_fd = app_srv_listen_ws(listen_url + 5, &ws_port);
        if (listen_fd < 0) {
            fprintf(stderr, "app-server: failed to listen on %s\n", listen_url);
            pico_local_runtime_shutdown();
            return 1;
        }
        client_fd = app_srv_ws_accept_handshake(listen_fd);
        if (client_fd < 0) {
            close(listen_fd);
            pico_local_runtime_shutdown();
            return 1;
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
            int wr = app_srv_ws_read_text(client_fd, &line, &len);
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
        const csilk_json_t* id_node = csilk_json_get(req, "id");
        const char*         method = csilk_json_get_string(req, "method");
        const csilk_json_t* params = csilk_json_get(req, "params");

        /* Client response to a server-initiated request (e.g. mcpServer/elicitation/request) */
        if ((!method || !method[0]) && id_node &&
            (csilk_json_get(req, "result") != NULL || csilk_json_get(req, "error") != NULL)) {
            const char* rid_str = csilk_json_is_string(id_node) ? csilk_json_string_value(id_node) : NULL;
            if (rid_str && rid_str[0]) {
                pthread_mutex_lock(&srv.state_lock);
                if (srv.elicit_active && strcmp(srv.elicit_req_id, rid_str) == 0) {
                    const csilk_json_t* res_node = csilk_json_get(req, "result");
                    char* rs = res_node ? csilk_json_serialize(res_node, NULL) : NULL;
                    snprintf(srv.elicit_response_json,
                             sizeof(srv.elicit_response_json),
                             "%s",
                             rs ? rs : "{\"action\":\"decline\"}");
                    free(rs);
                    srv.elicit_resolved = true;
                    pthread_cond_broadcast(&srv.approval_cond);
                }
                pthread_mutex_unlock(&srv.state_lock);
            }
            csilk_json_free(req);
            continue;
        }

        if (!method || !method[0]) {
            app_srv_send_error_with_id(&srv, id_node, -32600, "missing method");
        } else if (strcmp(method, "initialize") == 0) {
            app_srv_handle_initialize(&srv, id_node);
        } else if (strcmp(method, "workspace/set") == 0) {
            app_srv_handle_workspace_set(&srv, id_node, params);
        } else if (strcmp(method, "workspace/git_diff") == 0) {
            spawn_async_rpc(&srv, id_node, NULL, RPC_ASYNC_GIT_DIFF);
        } else if (strcmp(method, "turn/start") == 0) {
            app_srv_handle_turn_start(&srv, id_node, params);
        } else if (strcmp(method, "turn/steer") == 0) {
            app_srv_handle_turn_steer(&srv, id_node, params);
        } else if (strcmp(method, "turn/cancel") == 0 || strcmp(method, "turn/interrupt") == 0) {
            app_srv_handle_turn_cancel(&srv, id_node);
        } else if (strcmp(method, "approval/respond") == 0) {
            app_srv_handle_approval_respond(&srv, id_node, params);
        } else if (strcmp(method, "input/respond") == 0) {
            app_srv_handle_input_respond(&srv, id_node, params);
        } else if (strcmp(method, "workspace/files") == 0) {
            app_srv_handle_workspace_files(&srv, id_node, params);
        } else if (strcmp(method, "session/reset") == 0 || strcmp(method, "thread/start") == 0) {
            app_srv_handle_session_reset(&srv, id_node);
        } else if (strcmp(method, "session/list") == 0 || strcmp(method, "thread/list") == 0) {
            app_srv_handle_session_list(&srv, id_node);
        } else if (strcmp(method, "session/resume") == 0 || strcmp(method, "thread/resume") == 0) {
            app_srv_handle_session_resume(&srv, id_node, params);
        } else if (strcmp(method, "session/fork") == 0 || strcmp(method, "thread/fork") == 0) {
            app_srv_handle_session_fork(&srv, id_node, params);
        } else if (strcmp(method, "skills/list") == 0) {
            app_srv_handle_skills_list(&srv, id_node);
        } else if (strcmp(method, "prompts/list") == 0) {
            app_srv_handle_prompts_list(&srv, id_node);
        } else if (strcmp(method, "session/rename") == 0) {
            app_srv_handle_session_rename(&srv, id_node, params);
        } else if (strcmp(method, "session/delete") == 0) {
            app_srv_handle_session_delete(&srv, id_node, params);
        } else if (strcmp(method, "exec_policy/list") == 0) {
            app_srv_handle_exec_policy_list(&srv, id_node);
        } else if (strcmp(method, "exec_policy/add") == 0) {
            app_srv_handle_exec_policy_add(&srv, id_node, params);
        } else if (strcmp(method, "exec_policy/remove") == 0) {
            app_srv_handle_exec_policy_remove(&srv, id_node, params);
        } else if (strcmp(method, "mcp/list") == 0) {
            app_srv_handle_mcp_list(&srv, id_node);
        } else if (strcmp(method, "config/read") == 0) {
            app_srv_handle_config_read(&srv, id_node, params);
        } else if (strcmp(method, "config/update") == 0) {
            app_srv_handle_config_update(&srv, id_node, params);
        } else if (strcmp(method, "config/trust") == 0) {
            app_srv_handle_config_trust(&srv, id_node, params);
        } else if (strcmp(method, "doctor/run") == 0) {
            spawn_async_rpc(&srv, id_node, NULL, RPC_ASYNC_DOCTOR_RUN);
        } else if (strcmp(method, "session/search") == 0) {
            app_srv_handle_session_search(&srv, id_node, params);
        } else if (strcmp(method, "session/export") == 0) {
            app_srv_handle_session_export(&srv, id_node, params);
        } else if (strcmp(method, "mcp/add") == 0) {
            app_srv_handle_mcp_add(&srv, id_node, params);
        } else if (strcmp(method, "mcp/remove") == 0) {
            app_srv_handle_mcp_remove(&srv, id_node, params);
        } else if (strcmp(method, "session/compact") == 0 || strcmp(method, "thread/compact/start") == 0) {
            spawn_async_rpc(&srv, id_node, params, RPC_ASYNC_SESSION_COMPACT);
        } else if (strcmp(method, "session/undo") == 0) {
            app_srv_handle_session_undo(&srv, id_node);
        } else if (strcmp(method, "session/checkpoints") == 0) {
            app_srv_handle_session_checkpoints(&srv, id_node);
        } else if (strcmp(method, "session/rewind") == 0 || strcmp(method, "thread/rollback") == 0) {
            app_srv_handle_session_rewind(&srv, id_node, params);
        } else if (strcmp(method, "exec_policy/check") == 0) {
            app_srv_handle_exec_policy_check(&srv, id_node, params);
        } else if (strcmp(method, "mcp/toggle") == 0) {
            app_srv_handle_mcp_toggle(&srv, id_node, params);
        } else if (strcmp(method, "mcp/test") == 0) {
            spawn_async_rpc(&srv, id_node, params, RPC_ASYNC_MCP_TEST);
        } else if (strcmp(method, "mcp/resources") == 0) {
            app_srv_handle_mcp_resources(&srv, id_node, params);
        } else if (strcmp(method, "mcp/read_resource") == 0) {
            app_srv_handle_mcp_read_resource(&srv, id_node, params);
        } else if (strcmp(method, "features/list") == 0) {
            app_srv_handle_features_list(&srv, id_node);
        } else if (strcmp(method, "features/update") == 0) {
            app_srv_handle_features_update(&srv, id_node, params);
        } else if (strcmp(method, "hooks/list") == 0) {
            app_srv_handle_hooks_list(&srv, id_node);
        } else if (strcmp(method, "sandbox/status") == 0) {
            app_srv_handle_sandbox_status(&srv, id_node);
        } else if (strcmp(method, "model/list") == 0) {
            app_srv_handle_model_list(&srv, id_node);
        } else if (strcmp(method, "command/exec") == 0) {
            spawn_async_rpc(&srv, id_node, params, RPC_ASYNC_COMMAND_EXEC);
        } else if (strcmp(method, "command/exec/write") == 0) {
            app_srv_handle_command_exec_write(&srv, id_node, params);
        } else if (strcmp(method, "command/exec/resize") == 0) {
            app_srv_handle_command_exec_resize(&srv, id_node, params);
        } else if (strcmp(method, "command/exec/terminate") == 0) {
            app_srv_handle_command_exec_terminate(&srv, id_node, params);
        } else if (strcmp(method, "thread/read") == 0) {
            app_srv_handle_thread_read(&srv, id_node, params);
        } else if (strcmp(method, "thread/name/set") == 0) {
            app_srv_handle_session_rename(&srv, id_node, params);
        } else if (strcmp(method, "account/read") == 0) {
            app_srv_handle_account_read(&srv, id_node);
        } else if (strcmp(method, "process/list") == 0) {
            app_srv_handle_process_list(&srv, id_node);
        } else if (strcmp(method, "process/stop") == 0) {
            app_srv_handle_process_stop(&srv, id_node, params);
        } else if (strcmp(method, "subagent/list") == 0) {
            app_srv_handle_subagent_list(&srv, id_node);
        } else if (strcmp(method, "subagent/defs") == 0) {
            app_srv_handle_subagent_defs(&srv, id_node);
        } else if (strcmp(method, "subagent/get") == 0) {
            app_srv_handle_subagent_get(&srv, id_node, params);
        } else if (strcmp(method, "subagent/spawn") == 0) {
            app_srv_handle_subagent_spawn(&srv, id_node, params);
        } else if (strcmp(method, "subagent/send") == 0) {
            app_srv_handle_subagent_send(&srv, id_node, params);
        } else if (strcmp(method, "subagent/cancel") == 0) {
            app_srv_handle_subagent_cancel(&srv, id_node, params);
        } else if (strcmp(method, "subagent/close") == 0) {
            app_srv_handle_subagent_close(&srv, id_node, params);
        } else if (strcmp(method, "subagent/route") == 0) {
            app_srv_handle_subagent_route(&srv, id_node, params);
        } else if (strcmp(method, "subagent/auto_mode") == 0) {
            app_srv_handle_subagent_set_auto_mode(&srv, id_node, params);
        } else if (strcmp(method, "review/start") == 0) {
            app_srv_handle_review_start(&srv, id_node, params);
        } else if (strcmp(method, "worktree/list") == 0) {
            app_srv_handle_worktree_list(&srv, id_node);
        } else if (strcmp(method, "worktree/create") == 0) {
            app_srv_handle_worktree_create(&srv, id_node, params);
        } else if (strcmp(method, "worktree/diff") == 0) {
            app_srv_handle_worktree_diff(&srv, id_node, params);
        } else if (strcmp(method, "worktree/apply") == 0) {
            app_srv_handle_worktree_apply(&srv, id_node, params);
        } else if (strcmp(method, "worktree/merge") == 0) {
            app_srv_handle_worktree_merge(&srv, id_node, params);
        } else if (strcmp(method, "worktree/remove") == 0) {
            app_srv_handle_worktree_remove(&srv, id_node, params);
        } else if (strcmp(method, "worktree/clean") == 0) {
            app_srv_handle_worktree_clean(&srv, id_node, params);
        } else if (strcmp(method, "memories/list") == 0) {
            app_srv_handle_memories_list(&srv, id_node, params);
        } else if (strcmp(method, "memories/save") == 0) {
            app_srv_handle_memories_save(&srv, id_node, params);
        } else if (strcmp(method, "memories/delete") == 0) {
            app_srv_handle_memories_delete(&srv, id_node, params);
        } else if (strcmp(method, "memories/clear") == 0) {
            app_srv_handle_memories_clear(&srv, id_node, params);
        } else if (strcmp(method, "fs/readFile") == 0) {
            app_srv_handle_fs_read_file(&srv, id_node, params);
        } else if (strcmp(method, "fs/writeFile") == 0) {
            app_srv_handle_fs_write_file(&srv, id_node, params);
        } else if (strcmp(method, "fs/readDirectory") == 0) {
            app_srv_handle_fs_read_directory(&srv, id_node, params);
        } else if (strcmp(method, "fs/createDirectory") == 0) {
            app_srv_handle_fs_create_directory(&srv, id_node, params);
        } else if (strcmp(method, "fs/createUniqueDirectory") == 0) {
            app_srv_handle_fs_create_unique_directory(&srv, id_node, params);
        } else if (strcmp(method, "fs/getMetadata") == 0) {
            app_srv_handle_fs_get_metadata(&srv, id_node, params);
        } else if (strcmp(method, "fs/remove") == 0) {
            app_srv_handle_fs_remove(&srv, id_node, params);
        } else if (strcmp(method, "fs/copy") == 0) {
            app_srv_handle_fs_copy(&srv, id_node, params);
        } else if (strcmp(method, "fs/watch") == 0) {
            app_srv_handle_fs_watch(&srv, id_node, params);
        } else if (strcmp(method, "fs/unwatch") == 0) {
            app_srv_handle_fs_unwatch(&srv, id_node, params);
        } else if (strcmp(method, "config/value/write") == 0) {
            app_srv_handle_config_value_write(&srv, id_node, params);
        } else if (strcmp(method, "config/batchWrite") == 0) {
            app_srv_handle_config_batch_write(&srv, id_node, params);
        } else if (strcmp(method, "config/mcpServer/reload") == 0) {
            app_srv_handle_config_mcp_reload(&srv, id_node);
        } else if (strcmp(method, "configRequirements/read") == 0) {
            app_srv_handle_config_requirements_read(&srv, id_node);
        } else if (strcmp(method, "thread/attachment/add") == 0) {
            app_srv_handle_thread_attachment_add(&srv, id_node, params);
        } else if (strcmp(method, "thread/attachment/list") == 0) {
            app_srv_handle_thread_attachment_list(&srv, id_node, params);
        } else if (strcmp(method, "thread/attachment/remove") == 0) {
            app_srv_handle_thread_attachment_remove(&srv, id_node, params);
        } else if (strcmp(method, "thread/attachmentOwner/list") == 0) {
            app_srv_handle_thread_attachment_owner_list(&srv, id_node, params);
        } else if (strcmp(method, "threadSection/list") == 0) {
            app_srv_handle_thread_section_list(&srv, id_node, params);
        } else if (strcmp(method, "threadSection/create") == 0) {
            app_srv_handle_thread_section_create(&srv, id_node, params);
        } else if (strcmp(method, "threadSection/update") == 0) {
            app_srv_handle_thread_section_update(&srv, id_node, params);
        } else if (strcmp(method, "threadSection/delete") == 0) {
            app_srv_handle_thread_section_delete(&srv, id_node, params);
        } else if (strcmp(method, "thread/section/move") == 0) {
            app_srv_handle_thread_section_move(&srv, id_node, params);
        } else if (strcmp(method, "thread/goal/get") == 0) {
            app_srv_handle_thread_goal_get(&srv, id_node, params);
        } else if (strcmp(method, "thread/goal/set") == 0) {
            app_srv_handle_thread_goal_set(&srv, id_node, params);
        } else if (strcmp(method, "thread/goal/clear") == 0) {
            app_srv_handle_thread_goal_clear(&srv, id_node, params);
        } else if (strcmp(method, "mcpServer/tool/call") == 0) {
            spawn_async_rpc(&srv, id_node, params, RPC_ASYNC_MCP_TOOL_CALL);
        } else if (strcmp(method, "mcpServer/resource/read") == 0) {
            spawn_async_rpc(&srv, id_node, params, RPC_ASYNC_MCP_RESOURCE_READ);
        } else if (strcmp(method, "mcpServerStatus/list") == 0) {
            app_srv_handle_mcp_server_status_list(&srv, id_node, params);
        } else if (strcmp(method, "mcpServer/oauth/login") == 0) {
            app_srv_handle_mcp_server_oauth_login(&srv, id_node, params);
        } else if (strcmp(method, "elicitation/respond") == 0) {
            app_srv_handle_elicitation_respond(&srv, id_node, params);
        } else if (strcmp(method, "shutdown") == 0) {
            pthread_mutex_lock(&srv.state_lock);
            srv.shutdown_requested = true;
            srv.turn_cancel = true;
            pthread_cond_broadcast(&srv.approval_cond);
            pthread_mutex_unlock(&srv.state_lock);
            csilk_json_t* res = csilk_json_object();
            csilk_json_add_bool(res, "ok", true);
            app_srv_send_result_with_id(&srv, id_node, res);
            csilk_json_free(req);
            break;
        } else {
            app_srv_send_error_with_id(&srv, id_node, -32601, "method not found");
        }
        csilk_json_free(req);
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
    csilk_json_free(srv.history);
    pico_undo_stack_free(&srv.undo_stack);
    ai_approval_session_cache_free(&srv.approval_cache);
    pthread_cond_destroy(&srv.rpc_workers_cond);
    pthread_cond_destroy(&srv.approval_cond);
    pthread_mutex_destroy(&srv.state_lock);
    pthread_mutex_destroy(&srv.stdout_lock);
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
    pico_local_runtime_shutdown();
    return 0;
}

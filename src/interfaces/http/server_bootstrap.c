/**
 * @file server_bootstrap.c
 * @brief pico-agent service startup/shutdown flow
 *
 * Only retains authentication, AI runtime, SSE and task manager.
 */

#include "interfaces/http/server_bootstrap.h"

#include "application/auth/usecases.h"
#include "common/db.h"
#include "common/sse_async.h"
#include "infrastructure/config/key_manager.h"
#include "infrastructure/config/secret.h"
#include "interfaces/http/middlewares/cors_middleware.h"
#include "interfaces/http/middlewares/jwt_middleware.h"
#include "interfaces/http/middlewares/payload_crypto_middleware.h"
#include "interfaces/http/middlewares/rate_limit.h"
#include "interfaces/http/middlewares/security_headers_middleware.h"
#include "services/ai/ai_service.h"
#include "services/ai/trace/otel.h"

#include "interfaces/http/controllers/ai_controller.h"
#include "interfaces/http/controllers/ai_mcp_controller.h"
#include "interfaces/http/controllers/ai_memory_controller.h"
#include "interfaces/http/controllers/ai_trace_controller.h"
#include "interfaces/http/controllers/auth_controller.h"
#include "interfaces/http/controllers/cloud_automation_controller.h"
#include "interfaces/http/controllers/mcp_server_controller.h"
#include "interfaces/http/controllers/runner_controller.h"
#include "interfaces/http/controllers/skill_controller.h"
#include "interfaces/http/controllers/task_controller.h"
#include "application/automation/cloud_automation_scheduler.h"
#include "services/ai/runner/runner_broker.h"

#include "csilk/app/app.h"
#include "csilk/core/ctx/response.h"
#include "csilk/core/middleware.h"
#include "csilk/core/server/server.h"
#include "csilk/csilk.h"

#include <curl/curl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct pico_server_s {
    csilk_app_t*     app;
    csilk_db_pool_t* pool;
    int              port;
    int              workers;
    bool             curl_ready;
    bool             ai_ready;
    bool             sse_ready;
    bool             task_ready;
};

static void
set_err(char* err_buf, size_t err_cap, const char* fmt, ...)
{
    if (!err_buf || err_cap == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err_buf, err_cap, fmt, ap);
    va_end(ap);
}

static void
pico_loopback_only_middleware(csilk_ctx_t* c)
{
    const char* ip = csilk_ctx_get_client_ip(c);
    if (!ip || (strcmp(ip, "127.0.0.1") != 0 && strcmp(ip, "::1") != 0 &&
                strcmp(ip, "::ffff:127.0.0.1") != 0)) {
        csilk_json_error(c, CSILK_STATUS_FORBIDDEN, "Loopback access only");
        csilk_abort(c);
        return;
    }
    csilk_next(c);
}

void
pico_healthz_handler(csilk_ctx_t* c)
{
    csilk_json_string(c,
                      CSILK_STATUS_OK,
                      "{\"status\":\"up\",\"service\":\"pico-agent\"}");
}

static int
resolve_read_timeout_ms(void)
{
    const char* raw = getenv("PICO_AGENT_READ_TIMEOUT_MS");
    if (!raw || !raw[0]) {
        return 30000; /* csilk stops read_timer once headers/body are received, before SSE dispatch */
    }
    char* end = NULL;
    long  v = strtol(raw, &end, 10);
    if (end == raw || *end != '\0' || v < 0 || v > 600000) {
        return 30000;
    }
    return (int)v;
}

int
pico_server_create(const pico_server_options_t* opts,
                   pico_server_t**              out_srv,
                   char*                        err_buf,
                   size_t                       err_cap)
{
    if (!opts || !out_srv || opts->port <= 0) {
        set_err(err_buf, err_cap, "Invalid server options");
        return -1;
    }
    *out_srv = NULL;

    bool             curl_ready = false;
    bool             ai_ready = false;
    bool             otel_ready = false;
    bool             sse_ready = false;
    bool             task_ready = false;
    bool             runner_ready = false;
    csilk_db_pool_t* pool = NULL;
    csilk_app_t*     app = NULL;
    pico_server_t*   srv = NULL;

    /* libcurl global initialization must complete before any worker thread is created */
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        set_err(err_buf, err_cap, "curl_global_init failed");
        goto fail;
    }
    curl_ready = true;

    if (!config_secret_is_valid("JWT_SECRET")) {
        set_err(err_buf,
                err_cap,
                "JWT_SECRET is required and must be at least 32 characters "
                "(HS256 key entropy) and not a forbidden default placeholder "
                "(generate with: openssl rand -hex 32)");
        goto fail;
    }

    if (db_init(&pool) != 0 || !pool) {
        set_err(err_buf, err_cap, "Failed to initialize database");
        goto fail;
    }
    if (db_run_migrations(pool) != 0) {
        set_err(err_buf, err_cap, "Failed to run database migrations");
        goto fail;
    }
    printf("pico-agent: database initialized and migrations applied.\n");

    int workers = opts->workers;
    if (workers <= 0) {
        workers = 4;
        const char* env = getenv("PICO_AGENT_WORKERS");
        if (env && env[0]) {
            int parsed = atoi(env);
            if (parsed >= 1 && parsed <= 16) {
                workers = parsed;
            }
        }
    } else if (workers > 16) {
        workers = 16;
    }

    if (auth_key_init() != 0) {
        set_err(err_buf, err_cap, "Failed to initialize RSA key pair");
        goto fail;
    }
    ai_init(pool);
    ai_otel_init_from_env();
    otel_ready = true;
    ai_ready = true;
    if (mf_sse_async_pool_init(0) != 0) {
        set_err(err_buf, err_cap, "Failed to initialize AI SSE worker pool");
        goto fail;
    }
    sse_ready = true;
    if (task_controller_init(pool, 4) != 0) {
        set_err(err_buf, err_cap, "Failed to initialize async task manager");
        goto fail;
    }
    task_ready = true;
    if (cloud_automation_scheduler_start(pool) != 0) {
        set_err(err_buf, err_cap, "Failed to start cloud automation scheduler");
        goto fail;
    }
    runner_broker_init();
    runner_broker_set_max_concurrent_polls(16);
    if (runner_controller_init(8) != 0) {
        runner_broker_shutdown();
        set_err(err_buf, err_cap, "Failed to initialize runner poll worker pool");
        goto fail;
    }
    runner_ready = true;
    printf("pico-agent: RSA-2048 key pair initialized.\n");

    app = csilk_app_new(NULL);
    if (!app) {
        set_err(err_buf, err_cap, "Failed to create csilk app");
        goto fail;
    }
    mf_sse_async_attach_server(csilk_app_server(app));

    {
        csilk_config_t* scfg_wrap = csilk_app_config(app);
        if (scfg_wrap) {
            csilk_server_config_t scfg = scfg_wrap->server;
            scfg.worker_threads = workers;
            scfg.read_timeout_ms = resolve_read_timeout_ms();
            csilk_app_set_server_config(app, scfg);
            free(scfg_wrap);
        }
    }

    if (opts->loopback_only) {
        csilk_server_set_trust_proxy_headers(csilk_app_server(app), 0);
        csilk_app_use(app, pico_loopback_only_middleware);
    }

    csilk_app_use(app, csilk_recovery_handler);
    csilk_app_use(app, csilk_logger_handler);
    csilk_app_use(app, csilk_request_id_middleware);
    csilk_app_use(app, security_headers_middleware);
    csilk_app_use_group(app, "/api", rate_limit_auth_middleware);
    csilk_app_use(app, cors_middleware_wrapper);

    csilk_app_get(app, "/healthz", pico_healthz_handler);
    csilk_app_options(app, "/api/*path", cors_preflight_handler);
    csilk_app_options(app, "/mcp", cors_preflight_handler);

    csilk_app_use_group(app, "/api", payload_crypto_middleware);

    auth_usecase_set_jwt_invalidator(jwt_middleware_invalidate_user);
    csilk_app_use_group(app, "/api", jwt_middleware_wrapper);
    csilk_app_use_group(app, "/mcp", jwt_middleware_wrapper);
    csilk_app_use_group(app, "/mcp", mcp_rate_limit_middleware);

    register_auth_routes(app);
    register_ai_routes(app);
    register_cloud_automation_routes(app);
    register_ai_memory_routes(app);
    register_ai_mcp_routes(app);
    register_ai_trace_routes(app);
    register_skill_routes(app);
    register_task_routes(app);
    register_mcp_server_routes(app);
    register_runner_routes(app);

    srv = calloc(1, sizeof(*srv));
    if (!srv) {
        set_err(err_buf, err_cap, "Out of memory allocating server handle");
        goto fail;
    }
    srv->app = app;
    srv->pool = pool;
    srv->port = opts->port;
    srv->workers = workers;
    srv->curl_ready = true;
    srv->ai_ready = true;
    srv->sse_ready = true;
    srv->task_ready = true;

    *out_srv = srv;
    return 0;

fail:
    cloud_automation_scheduler_stop();
    if (runner_ready) {
        runner_broker_shutdown();
        runner_controller_shutdown();
    }
    if (task_ready) {
        task_controller_shutdown();
    }
    if (sse_ready) {
        mf_sse_async_pool_shutdown();
    }
    if (app) {
        csilk_app_free(app);
    }
    if (ai_ready) {
        ai_shutdown();
    }
    if (otel_ready) {
        ai_otel_flush_and_shutdown(2000);
    }
    if (pool) {
        csilk_db_pool_free(pool);
    }
    if (curl_ready) {
        curl_global_cleanup();
    }
    return -1;
}

int
pico_server_run(pico_server_t* srv)
{
    if (!srv || !srv->app) {
        return -1;
    }
    printf("pico-agent: starting on :%d with %d worker(s)\n", srv->port, srv->workers);
    return csilk_app_run(srv->app, srv->port);
}

void
pico_server_stop(pico_server_t* srv)
{
    if (!srv || !srv->app) {
        return;
    }
    cloud_automation_scheduler_stop();
    mf_sse_async_request_stop();
    runner_broker_shutdown();
    csilk_server_t* server = csilk_app_server(srv->app);
    if (server) {
        csilk_server_stop(server);
    }
}

void
pico_server_destroy(pico_server_t* srv)
{
    if (!srv) {
        return;
    }
    cloud_automation_scheduler_stop();
    mf_sse_async_pool_shutdown();
    runner_broker_shutdown();
    runner_controller_shutdown();
    task_controller_shutdown();
    if (srv->app) {
        csilk_app_free(srv->app);
        srv->app = NULL;
    }
    ai_shutdown();
    ai_otel_flush_and_shutdown(2000);
    if (srv->pool) {
        db_wal_checkpoint(srv->pool);
        csilk_db_pool_free(srv->pool);
        srv->pool = NULL;
    }
    if (srv->curl_ready) {
        curl_global_cleanup();
    }
    free(srv);
}

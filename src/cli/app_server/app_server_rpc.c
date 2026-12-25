#include "cli/app_server/app_server_rpc.h"
#include "cli/app_server/app_server_priv.h"
#include "csilk/core/json/json.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

void
app_srv_retain(app_server_t* srv)
{
    if (srv) {
        atomic_fetch_add_explicit(&srv->ref_count, 1, memory_order_relaxed);
    }
}

void
app_srv_release(app_server_t* srv)
{
    if (!srv) {
        return;
    }
    if (atomic_fetch_sub_explicit(&srv->ref_count, 1, memory_order_acq_rel) == 1) {
        csilk_json_free(srv->history);
        pico_undo_stack_free(&srv->undo_stack);
        ai_approval_session_cache_free(&srv->approval_cache);
        pthread_cond_destroy(&srv->rpc_workers_cond);
        pthread_cond_destroy(&srv->approval_cond);
        pthread_mutex_destroy(&srv->state_lock);
        pthread_mutex_destroy(&srv->stdout_lock);
        free(srv);
    }
}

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
    case RPC_ASYNC_MCP_RESOURCES:
        app_srv_handle_mcp_resources(srv, job->id_copy, job->params_copy);
        break;
    case RPC_ASYNC_MCP_READ_RESOURCE:
        app_srv_handle_mcp_read_resource(srv, job->id_copy, job->params_copy);
        break;
    case RPC_ASYNC_SUBAGENT_SPAWN:
        app_srv_handle_subagent_spawn(srv, job->id_copy, job->params_copy);
        break;
    case RPC_ASYNC_SUBAGENT_SEND:
        app_srv_handle_subagent_send(srv, job->id_copy, job->params_copy);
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
    app_srv_release(srv);
    return NULL;
}

void
app_srv_spawn_async_rpc(app_server_t*       srv,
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
    if ((id_node && !job->id_copy) || (params && !job->params_copy)) {
        csilk_json_free(job->id_copy);
        csilk_json_free(job->params_copy);
        free(job);
        app_srv_send_error_with_id(srv, id_node, -32000, "out of memory");
        return;
    }

    pthread_mutex_lock(&srv->state_lock);
    if (srv->shutdown_requested) {
        pthread_mutex_unlock(&srv->state_lock);
        csilk_json_free(job->id_copy);
        csilk_json_free(job->params_copy);
        free(job);
        app_srv_send_error_with_id(srv, id_node, -32000, "server is shutting down");
        return;
    }
    srv->active_rpc_workers++;
    app_srv_retain(srv);
    pthread_t th;
    if (pthread_create(&th, NULL, rpc_async_worker, job) != 0) {
        app_srv_release(srv);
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

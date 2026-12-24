#include "services/ai/workflow/ai_workflow_service.h"
#include "services/ai/workflow/engine.h"
#include "services/ai/workflow/executor.h"
#include "infrastructure/repositories/ai_session_repo_impl.h"
#include "common/ctx.h"
#include "common/db.h"
#include "common/response.h"
#include "common/sse.h"
#include "common/sse_async.h"
#include <stdlib.h>

csilk_json_t*
ai_workflow_get_definitions_json(void)
{
    return ai_workflow_get_all_definitions_json();
}

typedef struct {
    const ai_workflow_graph_t* graph;
    ai_wf_context_t*           wf_ctx;
    csilk_json_t*              body;
} ai_workflow_async_job_t;

static void
ai_workflow_async_cleanup(void* raw)
{
    ai_workflow_async_job_t* job = (ai_workflow_async_job_t*)raw;
    if (!job) {
        return;
    }
    if (job->wf_ctx) {
        ai_wf_context_free(job->wf_ctx);
        job->wf_ctx = NULL;
    }
    if (job->body) {
        csilk_json_free(job->body);
        job->body = NULL;
    }
    free(job);
}

static void
ai_workflow_async_run(csilk_ctx_t* c, void* raw)
{
    ai_workflow_async_job_t* job = (ai_workflow_async_job_t*)raw;
    if (!job || !c || !job->graph || !job->wf_ctx) {
        return;
    }
    volatile bool client_cancelled = mf_sse_async_is_stopping();
    job->wf_ctx->cancel_token = &client_cancelled;
    ai_workflow_execute_stream(c, job->graph, job->wf_ctx);
}

void
ai_workflow_run_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    const char*         workflow_id = csilk_json_get_string(body, "workflow_id");
    int64_t             session_id = (int64_t)db_get_num(body, "session_id");
    const csilk_json_t* params = csilk_json_get(body, "params");

    if (!workflow_id || !workflow_id[0]) {
        csilk_json_free(body);
        respond_bad_request(c, "Missing workflow_id");
        return;
    }

    const ai_workflow_graph_t* graph = ai_workflow_find(workflow_id);
    if (!graph) {
        csilk_json_free(body);
        respond_bad_request(c, "Specified workflow not found");
        return;
    }

    csilk_db_pool_t* pool = db_get_pool();

    if (session_id > 0) {
        csilk_json_t* sess = mf_ai_session_get(pool, user_id, session_id);
        if (!sess) {
            csilk_json_free(body);
            respond_not_found(c);
            return;
        }
        csilk_json_free(sess);
    }

    ai_wf_context_t* wf_ctx = ai_wf_context_create(pool, user_id, session_id, params);
    if (!wf_ctx) {
        csilk_json_free(body);
        respond_error(c, 1002, "Failed to allocate workflow context");
        return;
    }
    /* User prompt: display text passed by the frontend (defaults to the workflow title), persisted to session history */
    const char* user_content = csilk_json_get_string(body, "content");
    snprintf(wf_ctx->user_prompt,
             sizeof(wf_ctx->user_prompt),
             "%s",
             (user_content && user_content[0]) ? user_content : "🪄 Starting workflow");
    const char* req_pm = csilk_json_get_string(body, "privacy_mode");
    snprintf(wf_ctx->privacy_mode, sizeof(wf_ctx->privacy_mode), "%s", req_pm ? req_pm : "");

    ai_workflow_async_job_t* job = (ai_workflow_async_job_t*)calloc(1, sizeof(*job));
    if (!job) {
        ai_wf_context_free(wf_ctx);
        csilk_json_free(body);
        respond_error(c, 500, "Failed to allocate async workflow task");
        return;
    }
    job->graph = graph;
    job->wf_ctx = wf_ctx;
    job->body = body;

    bool async_ready = mf_sse_async_is_available();
    if (async_ready) {
        mf_sse_init(c);
    }

    int sub_rc = mf_sse_async_submit(c, ai_workflow_async_run, job, ai_workflow_async_cleanup);
    if (sub_rc == 0) {
        return;
    }
    if (sub_rc == 1) {
        ai_workflow_async_run(c, job);
        ai_workflow_async_cleanup(job);
        return;
    }
    if (async_ready) {
        mf_sse_end(c);
    } else {
        respond_error(c, 503, "AI streaming service is shutting down");
    }
    ai_workflow_async_cleanup(job);
}
